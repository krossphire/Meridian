/*
 * Meridian — rotator controller for the Green Heron RT-21.
 * Copyright (C) 2026 Andrew, K5PO
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "MainWindow.h"

#include "StatusTone.h"

#include "GlobeWidget.h"
#include "SettingsDialog.h"
#include "core/Coordinates.h"
#include "map/Dxcc.h"
#include "core/Bearing.h"
#include "core/Gridsquare.h"

#include <cmath>
#include "rotor/Reconnect.h"
#include "rotor/Rt21Driver.h"
#include "rotor/TrafficLog.h"
#include "rotor/UserFiles.h"
#include "sources/CredentialStore.h"
#include "sources/QrzClient.h"
#include "sources/DxKeeperSource.h"
#include "sources/QlogSource.h"
#include "sources/N1mmSource.h"
#include "sources/WsjtSource.h"

#include <QDateTime>
#include <QFile>
#include <QKeyEvent>
#include <QSet>
#include <QSettings>
#include <QShortcut>
#include <QTimer>

#include <utility>

#if defined(Q_OS_WIN)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

MainWindow::MainWindow(AppConfig initial, QSettings *store, QWidget *parent)
    : QMainWindow(parent)
    , config(std::move(initial))
    , settings(store)
{
    setWindowTitle(QStringLiteral("Meridian ") + QString::fromLatin1(MERIDIAN_VERSION));
    TrafficLog::instance().setEnabled(config.trafficLog);
    globe = new GlobeWidget;
    setCentralWidget(globe);
    resize(880, 920);

    loadMaps();

    connect(globe, &GlobeWidget::bearingRequested, this, [this](double azimuth) {
        if (link)
            link->goTo(azimuth);
    });
    connect(globe, &GlobeWidget::headingEdited, this, [this](double azimuth) {
        if (link)
            link->goTo(azimuth);
    });
    connect(globe, &GlobeWidget::stopRequested, this, [this]() {
        if (link)
            link->stopMotion();
    });
    connect(globe, &GlobeWidget::settingsRequested, this, &MainWindow::openSettings);
    connect(globe, &GlobeWidget::callsignSubmitted, this, [this](const QString &call, const QString &grid) {
        offerStation(call, grid, 0, 0, false, true, true);
    });
    refreshQrz();
    refreshWsjt();
    refreshN1mm();
    refreshDxKeeper();
    refreshQlog();
    connect(globe, &GlobeWidget::rotorSelected, this, [this](int index) {
        if (index < 0 || index >= config.rotors.size() || index == config.active)
            return;
        config.active = index;
        persistConfig();
        connectActive();
    });

    auto *settingsShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Comma), this);
    connect(settingsShortcut, &QShortcut::activated, this, &MainWindow::openSettings);

    applyHome();
    QStringList names;
    for (const RotorEndpoint &rotor : config.rotors)
        names.append(rotor.name);
    globe->setRotors(names, config.active);
    globe->setShowSun(config.showSun);
    globe->setCompassVisible(config.compassButtons);
    globe->setLoggerBeamEnabled(config.loggerBeamButton);
    globe->setShowTargetLine(config.showTargetBearingLine);
    connectActive();

    statusTimer = new QTimer(this);
    statusTimer->setInterval(1000);
    connect(statusTimer, &QTimer::timeout, this, [this]() { refreshStatus(); });
    statusTimer->start();
    refreshStatus();
}

MainWindow::~MainWindow()
{
    if (settingsUi)
        settingsUi->setDriver(nullptr);
    const auto owned = drivers.values();
    for (Rt21Driver *driver : owned)
        disconnect(driver, nullptr, this, nullptr);
    link = nullptr;
}

void MainWindow::loadMaps()
{
    auto read = [](const QString &path, GeoLayer &layer) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        return loadGeoLayer(file.readAll(), layer);
    };
    QFile zipsFile(QStringLiteral(":/data/zcta.bin"));
    mapsOk = read(QStringLiteral(":/data/map110.bin"), low) && read(QStringLiteral(":/data/map50.bin"), high)
             && zipsFile.open(QIODevice::ReadOnly) && zips.load(zipsFile.readAll());
    QFile dxccFile(QStringLiteral(":/data/dxcc.bin"));
    QFile dxccNames(QStringLiteral(":/data/dxcc-names.tsv"));
    QFile dxccPrefixes(QStringLiteral(":/data/dxcc-prefixes.tsv"));
    if (dxccFile.open(QIODevice::ReadOnly) && dxccNames.open(QIODevice::ReadOnly)) {
        QByteArray prefixes;
        if (dxccPrefixes.open(QIODevice::ReadOnly))
            prefixes = dxccPrefixes.readAll();
        loadDxcc(dxccFile.readAll(), dxccNames.readAll(), prefixes);
    }
    if (mapsOk)
        globe->setLayers(&low, &high);
}

void MainWindow::applyHome()
{
    QString error;
    const auto location = resolveHome(config.homeText, config.homeLatitude, config.homeLongitude, &zips, &error);
    if (location)
        globe->setHome(location->latitude, location->longitude);
    else
        globe->clearHome();
    if (pendingActive)
        offerStation(pendingCall, pendingGrid, pendingLat, pendingLon, pendingPoint, false);
}

void MainWindow::connectActive()
{
    syncDrivers();
}

void MainWindow::persistConfig()
{
    const bool wrote = UserFiles::save(config);
    if (settingsUi)
        settingsUi->noteSettingsWrite(wrote);
}

void MainWindow::applyConfig(const AppConfig &saved)
{
    config = saved;
    TrafficLog::instance().setEnabled(config.trafficLog);
    persistConfig();
    applyHome();
    QStringList names;
    for (const RotorEndpoint &rotor : config.rotors)
        names.append(rotor.name);
    globe->setRotors(names, config.active);
    globe->setShowSun(config.showSun);
    globe->setCompassVisible(config.compassButtons);
    globe->setLoggerBeamEnabled(config.loggerBeamButton);
    globe->setShowTargetLine(config.showTargetBearingLine);
    refreshQrz();
    refreshWsjt();
    refreshN1mm();
    refreshDxKeeper();
    refreshQlog();
    syncDrivers();
}

void MainWindow::refreshN1mm()
{
    if (!n1mm) {
        n1mm = new N1mmSource(this);
        connect(n1mm, &N1mmSource::lookup, this, [this](const QString &call, const QString &grid) {
            offerStation(call, grid);
        });
        connect(n1mm, &N1mmSource::contactLogged, this, [this]() { offerStation(QString(), QString()); });
        connect(n1mm, &N1mmSource::note, this, [this](const QString &text) {
            if (globe)
                globe->setStatusLine(text, StatusTone::Neutral);
        });
    }
    n1mm->listen(config.n1mmPort);
}

void MainWindow::refreshDxKeeper()
{
    if (!dxKeeper) {
        dxKeeper = new DxKeeperSource(this);
        connect(dxKeeper, &DxKeeperSource::station, this, [this](const QString &call, const QString &grid) {
            offerStation(call, grid);
        });
        connect(dxKeeper, &DxKeeperSource::cleared, this, [this]() { offerStation(QString(), QString()); });
    }
    dxKeeper->setEnabled(config.dxKeeper);
}

void MainWindow::refreshQlog()
{
    if (!qlog) {
        qlog = new QlogSource(this);
        connect(qlog, &QlogSource::currentContact, this,
                [this](const QString &call, const QString &grid, double azimuth, bool haveAzimuth) {
                    if (call.isEmpty()) {
                        offerStation(QString(), QString());
                        return;
                    }
                    if (!globe->hasHome()) {
                        offerStation(call, grid);
                        return;
                    }
                    // The grid is Meridian's bearing from the saved home.
                    // QLog's azimuth is used only when that grid is missing.
                    const QString usable = Gridsquare::normalize(grid);
                    if (!usable.isEmpty()) {
                        offerStation(call, usable);
                    } else if (haveAzimuth && std::isfinite(azimuth)) {
                        pendingCall = call.trimmed().toUpper();
                        pendingGrid.clear();
                        pendingLat = 0;
                        pendingLon = 0;
                        pendingPoint = false;
                        pendingActive = true;
                        globe->setBeamOffer(pendingCall, clampRt21Azimuth(azimuth));
                    } else {
                        offerStation(call, QString());
                    }
                });
    }
    qlog->listen(config.qlogPort);
}

void MainWindow::refreshWsjt()
{
    if (!wsjt) {
        wsjt = new WsjtSource(this);
        connect(wsjt, &WsjtSource::dxStation, this, [this](const QString &call, const QString &grid) {
            offerStation(call, grid);
        });
        connect(wsjt, &WsjtSource::note, this, [this](const QString &text) {
            if (globe)
                globe->setStatusLine(text, StatusTone::Neutral);
        });
    }
    wsjt->listen(config.wsjtPort, config.wsjtMulticast);
}

void MainWindow::refreshQrz()
{
    if (!qrz) {
        qrz = new QrzClient(this);
        connect(qrz, &QrzClient::located, this,
                [this](const QString &call, const QString &grid, double latitude, double longitude, bool havePoint) {
                    if (!pendingCall.isEmpty() && !call.isEmpty()
                        && call.compare(pendingCall, Qt::CaseInsensitive) != 0)
                        return;
                    offerStation(call.isEmpty() ? pendingCall : call, grid, latitude, longitude, havePoint, false);
                });
        connect(qrz, &QrzClient::note, this, [this](const QString &text) {
            if (!globe || quietQrz)
                return;
            const bool setup = text == QStringLiteral("QRZ login needed");
            globe->setStatusLine(text, setup ? StatusTone::Busy : StatusTone::Failure);
            findNoteUntilMs = QDateTime::currentMSecsSinceEpoch() + 8000;
        });
        connect(qrz, &QrzClient::lookupFinished, this, [this](bool) {
            quietQrz = false;
            if (globe)
                globe->setFindBusy(false);
        });
    }
    qrz->setUsername(config.qrzUsername);
}

void MainWindow::offerStation(const QString &call, const QString &grid, double latitude, double longitude,
                             bool havePoint, bool allowLookup, bool manual)
{
    if (!globe)
        return;
    if (call.trimmed().isEmpty()) {
        pendingCall.clear();
        pendingActive = false;
        globe->clearBeamOffer();
        return;
    }
    pendingCall = call.trimmed().toUpper();
    pendingGrid = grid;
    pendingLat = latitude;
    pendingLon = longitude;
    pendingPoint = havePoint;
    pendingActive = true;
    const bool gridMissing = Gridsquare::normalize(grid).isEmpty();
    // A logger packet must not ask QRZ, or flash "QRZ login needed", unless a
    // login is already saved. Typing Find > is the explicit request.
    auto requestLookup = [&](bool quiet) {
        if (!allowLookup || !qrz)
            return;
        if (!manual && !qrz->configured())
            return;
        if (quiet && !qrz->configured())
            return;
        quietQrz = quiet;
        if (!quiet)
            globe->setFindBusy(true);
        qrz->lookup(pendingCall);
    };
    if (!globe->hasHome()) {
        globe->showBeamNote(QStringLiteral("Set your grid in Settings"));
        globe->setFindBusy(false);
        if (!havePoint && gridMissing)
            requestLookup(false);
        return;
    }
    double lat = latitude;
    double lon = longitude;
    if (!havePoint) {
        const QString fullGrid = Gridsquare::normalize(grid);
        if (!fullGrid.isEmpty() && Gridsquare::toLatLon(fullGrid, lat, lon)) {
            const QString note = fullGrid.size() <= 4 ? QStringLiteral("approx. — 4-character grid") : QString();
            double bearing = 0;
            if (!Gridsquare::bearingTo(globe->homeLat(), globe->homeLon(), lat, lon, bearing)) {
                globe->clearBeamOffer();
                globe->setFindBusy(false);
                return;
            }
            globe->setFindBusy(false);
            globe->setBeamOffer(pendingCall, bearing, note);
            // A 4-character logger grid is shown at once, then replaced by QRZ
            // coordinates when a login is saved. A miss leaves the grid beam
            // and does not write a status line.
            if (fullGrid.size() <= 4 && !manual)
                requestLookup(true);
            return;
        }
        bool local = false;
        if (const auto place = dxccForCallsign(pendingCall)) {
            if (place->havePoint) {
                lat = place->latitude;
                lon = place->longitude;
                local = true;
            } else {
                for (const GeoCountry &country : high.countries) {
                    if (country.name.compare(place->country, Qt::CaseInsensitive) != 0)
                        continue;
                    lat = country.labelLat;
                    lon = country.labelLon;
                    local = true;
                    break;
                }
            }
        }
        if (local) {
            double bearing = 0;
            if (Gridsquare::bearingTo(globe->homeLat(), globe->homeLon(), lat, lon, bearing))
                globe->setBeamOffer(pendingCall, bearing, QStringLiteral("approx. — country center"));
            else
                local = false;
        }
        if (!local)
            globe->clearBeamOffer();
        if (gridMissing)
            requestLookup(false);
        else if (globe)
            globe->setFindBusy(false);
        return;
    }
    // QRZ (and any other fix) already supplied degrees. Do not replace them with the grid center.
    double bearing = 0;
    if (!Gridsquare::bearingTo(globe->homeLat(), globe->homeLon(), lat, lon, bearing)) {
        globe->clearBeamOffer();
        globe->setFindBusy(false);
        return;
    }
    globe->setFindBusy(false);
    globe->setBeamOffer(pendingCall, bearing);
}

void MainWindow::refreshStatus()
{
    if (!globe)
        return;
    if (QDateTime::currentMSecsSinceEpoch() < findNoteUntilMs)
        return;
    const RotorEndpoint *active = config.activeRotor();
    if (!active || !active->configured()) {
        globe->setStatusLine(QStringLiteral("Set up your RT-21 in settings"), StatusTone::Neutral);
        globe->setHeadingStale(false);
        return;
    }
    QString line;
    StatusTone tone = StatusTone::Neutral;
    if (link && !link->transientNote().isEmpty()) {
        line = link->transientNote();
        tone = statusTone(line);
    } else if (link) {
        const auto state = link->link();
        if (state == Rt21Driver::Link::Failed || state == Rt21Driver::Link::Off
            || state == Rt21Driver::Link::Connecting) {
            if (state == Rt21Driver::Link::Failed && link->lastSeenMs() < 0 && !link->detail().isEmpty()) {
                line = link->detail();
            } else if (link->lastSeenMs() >= 0) {
                const qint64 secs = std::max<qint64>(0, (QDateTime::currentMSecsSinceEpoch() - link->lastSeenMs()) / 1000);
                line = lastSeenPhrase(secs);
            } else if (state == Rt21Driver::Link::Connecting) {
                line = link->detail();
            } else {
                line = QStringLiteral("RT-21 not connected");
            }
            tone = state == Rt21Driver::Link::Connecting ? StatusTone::Busy : StatusTone::Failure;
        }
    }
    globe->setStatusLine(line, tone);
    bool stale = link && link->link() == Rt21Driver::Link::Failed;
    if (!stale && link && link->lastSeenMs() >= 0
        && (link->link() == Rt21Driver::Link::On || link->link() == Rt21Driver::Link::Moving)) {
        const qint64 age = QDateTime::currentMSecsSinceEpoch() - link->lastSeenMs();
        stale = age > qint64(link->currentPollMs()) * 2;
    }
    globe->setHeadingStale(stale);
}

void MainWindow::retireDriver(const QString &id)
{
    Rt21Driver *old = drivers.take(id);
    if (!old)
        return;
    if (link == old) {
        disconnect(old, nullptr, this, nullptr);
        link = nullptr;
    }
    old->retire();
    old->deleteLater();
}

void MainWindow::adopt(Rt21Driver *driver)
{
    if (link == driver)
        return;
    if (link)
        disconnect(link, nullptr, this, nullptr);
    link = driver;
    if (!link)
        return;
    connect(link, &Rt21Driver::headingChanged, this, [this](double azimuth) { globe->setHeading(azimuth); });
    connect(link, &Rt21Driver::targetChanged, this, [this](double azimuth, bool active) {
        globe->setTarget(active ? std::optional<double>(azimuth) : std::nullopt);
    });
    connect(link, &Rt21Driver::linkChanged, this, [this](Rt21Driver::Link state, const QString &detail) {
        GlobeWidget::Link shown = GlobeWidget::Link::Off;
        switch (state) {
        case Rt21Driver::Link::Connecting:
            shown = GlobeWidget::Link::Connecting;
            break;
        case Rt21Driver::Link::On:
            shown = GlobeWidget::Link::On;
            break;
        case Rt21Driver::Link::Moving:
            shown = GlobeWidget::Link::Moving;
            break;
        case Rt21Driver::Link::Failed:
            shown = GlobeWidget::Link::Failed;
            break;
        case Rt21Driver::Link::Off:
            shown = GlobeWidget::Link::Off;
            break;
        }
        globe->setLink(shown, detail);
        refreshStatus();
    });
    connect(link, &Rt21Driver::statusNote, this, [this](const QString &) { refreshStatus(); });
    connect(link, &Rt21Driver::headingChanged, this, [this](double) { refreshStatus(); });
    connect(link, &Rt21Driver::networkFinished, this, [this](bool ok, const QString &) {
        if (!ok || config.networkConnection)
            return;
        config.networkConnection = true;
        persistConfig();
        if (settingsUi)
            settingsUi->setNetworkConnection(true);
    });
    link->setIdlePollSeconds(config.idlePollSeconds);
    link->setNetworkModuleEnabled(config.networkConnection);
}

void MainWindow::syncDrivers()
{
    QSet<QString> keep;
    Rt21Driver *want = nullptr;
    const RotorEndpoint *active = config.activeRotor();
    for (const RotorEndpoint &rotor : config.rotors) {
        if (rotor.id.isEmpty())
            continue;
        keep.insert(rotor.id);
        const bool isActive = active && active->id == rotor.id;
        Rt21Driver *driver = drivers.value(rotor.id, nullptr);
        if (driver && isActive && !driver->serves(rotor)) {
            // Transport, host, or port changed. The old driver is fully shut
            // down before the replacement exists in the map.
            retireDriver(rotor.id);
            driver = nullptr;
        }
        if (!driver) {
            driver = new Rt21Driver(this);
            drivers.insert(rotor.id, driver);
        }
        driver->setIdlePollSeconds(config.idlePollSeconds);
        if (isActive && rotor.transport == RotorEndpoint::Transport::Tcp && rotor.configured()
            && !config.networkConnection) {
            config.networkConnection = true;
            persistConfig();
            if (settingsUi)
                settingsUi->setNetworkConnection(true);
        }
        driver->setNetworkModuleEnabled(config.networkConnection);
        if (isActive)
            want = driver;
        else if (driver->link() != Rt21Driver::Link::Off)
            driver->disconnectLink();
        if (isActive && !rotor.configured() && driver->link() != Rt21Driver::Link::Off)
            driver->disconnectLink();
    }
    const QStringList ids = drivers.keys();
    for (const QString &id : ids) {
        if (!keep.contains(id))
            retireDriver(id);
    }
    if (want) {
        adopt(want);
        const RotorEndpoint *rotor = config.activeRotor();
        if (rotor && rotor->configured() && !want->serves(*rotor))
            want->connectEndpoint(*rotor);
        else if (rotor && rotor->configured()
                 && (want->link() == Rt21Driver::Link::Off || want->link() == Rt21Driver::Link::Failed))
            want->connectEndpoint(*rotor);
        else if (rotor && !rotor->configured() && want->link() != Rt21Driver::Link::Off)
            want->disconnectLink();
    } else {
        adopt(nullptr);
        globe->setHeading(std::nullopt);
        globe->setTarget(std::nullopt);
        globe->setLink(GlobeWidget::Link::Off, QStringLiteral("Disconnected"));
    }
    if (settingsUi)
        settingsUi->setDriver(link);
}

void MainWindow::openSettings()
{
    if (!settingsUi) {
        settingsUi = new SettingsDialog(config, &zips, link, this);
        connect(settingsUi, &SettingsDialog::configSaved, this, [this](const AppConfig &saved) {
            applyConfig(saved);
        });
    } else {
        settingsUi->setConfig(config);
    }
    settingsUi->show();
    settingsUi->raise();
    settingsUi->activateWindow();
}

SettingsDialog *MainWindow::settingsDialog()
{
    openSettings();
    return settingsUi;
}

void MainWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape || event->key() == Qt::Key_Space) {
        link->stopMotion();
        return;
    }
    QMainWindow::keyPressEvent(event);
}

#if defined(Q_OS_WIN)
bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, qintptr *result)
{
    if (eventType == "windows_generic_MSG" && message) {
        const auto *msg = static_cast<const MSG *>(message);
        if (msg->message == WM_POWERBROADCAST) {
            TrafficLog::instance().note(
                QStringLiteral("power broadcast 0x%1").arg(static_cast<qulonglong>(msg->wParam), 0, 16));
            if (msg->wParam == PBT_APMSUSPEND) {
                for (Rt21Driver *driver : std::as_const(drivers)) {
                    if (driver)
                        driver->suspendForPower();
                }
            } else if (msg->wParam == PBT_APMRESUMEAUTOMATIC || msg->wParam == PBT_APMRESUMESUSPEND) {
                for (Rt21Driver *driver : std::as_const(drivers)) {
                    if (driver)
                        driver->resumeFromPower();
                }
            }
        }
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}
#endif
