/*
 * Meridian — rotator controller for the Green Heron RT-21.
 * Copyright (C) 2026 Andrew, K5PO
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

// No serial port, no rotator, no driver. Fake objects only.

#include "rotor/BoundedClose.h"
#include "rotor/PowerGate.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QObject>
#include <QTest>
#include <QThread>

#include <atomic>
#include <memory>
#include <utility>

namespace {

class TrackedObject : public QObject {
    Q_OBJECT
public:
    explicit TrackedObject(std::shared_ptr<std::atomic<bool>> destroyedFlag)
        : m_destroyed(std::move(destroyedFlag))
    {
    }

    ~TrackedObject() override
    {
        if (m_destroyed)
            m_destroyed->store(true, std::memory_order_release);
    }

private:
    std::shared_ptr<std::atomic<bool>> m_destroyed;
};

} // namespace

class TestPower : public QObject {
    Q_OBJECT

private slots:
    void closeOnWorkerFast()
    {
        const Qt::HANDLE testThreadId = QThread::currentThreadId();
        auto destroyed = std::make_shared<std::atomic<bool>>(false);
        auto ran = std::make_shared<std::atomic<bool>>(false);
        auto ranOnOtherThread = std::make_shared<std::atomic<bool>>(false);

        auto *obj = new TrackedObject(destroyed);
        const int before = Meridian::abandonedCloseCount();

        const bool ok = Meridian::closeOnWorker(
            obj,
            [testThreadId, ran, ranOnOtherThread](QObject *) {
                ran->store(true, std::memory_order_release);
                ranOnOtherThread->store(QThread::currentThreadId() != testThreadId,
                                        std::memory_order_release);
            },
            2000);

        QVERIFY(ok);
        QVERIFY(ran->load(std::memory_order_acquire));
        QVERIFY(ranOnOtherThread->load(std::memory_order_acquire));
        QVERIFY(destroyed->load(std::memory_order_acquire));
        QCOMPARE(Meridian::abandonedCloseCount(), before);
        QCoreApplication::processEvents();
    }

    void closeOnWorkerTimeout()
    {
        auto destroyed = std::make_shared<std::atomic<bool>>(false);
        auto *obj = new TrackedObject(destroyed);
        const int before = Meridian::abandonedCloseCount();

        QElapsedTimer elapsed;
        elapsed.start();
        const bool ok = Meridian::closeOnWorker(
            obj,
            [](QObject *) { QThread::msleep(600); },
            100);

        QVERIFY(!ok);
        QVERIFY2(elapsed.elapsed() < 400,
                 qPrintable(QStringLiteral("elapsed=%1 ms").arg(elapsed.elapsed())));
        QCOMPARE(Meridian::abandonedCloseCount(), before + 1);

        QTRY_VERIFY_WITH_TIMEOUT(destroyed->load(std::memory_order_acquire), 2000);
        QTest::qWait(50);
    }

    void closeOnWorkerNull()
    {
        const int before = Meridian::abandonedCloseCount();
        bool called = false;
        const bool ok = Meridian::closeOnWorker(
            nullptr,
            [&called](QObject *) { called = true; },
            100);
        QVERIFY(ok);
        QVERIFY(!called);
        QCOMPARE(Meridian::abandonedCloseCount(), before);
    }

    void powerGateTransitions()
    {
        using Action = Meridian::PowerGate::Action;

        Meridian::PowerGate gate;
        QVERIFY(!gate.suspended());
        QCOMPARE(gate.onResume(), Action::None);

        // Wanted link: suspend -> CloseLink, repeated suspend -> None,
        // resume -> Reconnect, repeated resume -> None.
        QCOMPARE(gate.onSuspend(true), Action::CloseLink);
        QVERIFY(gate.suspended());
        QCOMPARE(gate.onSuspend(false), Action::None);
        QVERIFY(gate.suspended());
        QCOMPARE(gate.onResume(), Action::Reconnect);
        QVERIFY(!gate.suspended());
        QCOMPARE(gate.onResume(), Action::None);

        // Idle link: suspend -> None, resume -> None.
        QCOMPARE(gate.onSuspend(false), Action::None);
        QVERIFY(gate.suspended());
        QCOMPARE(gate.onResume(), Action::None);
        QVERIFY(!gate.suspended());

        // Cancel after suspend clears state so resume does nothing.
        QCOMPARE(gate.onSuspend(true), Action::CloseLink);
        QVERIFY(gate.suspended());
        gate.cancel();
        QVERIFY(!gate.suspended());
        QCOMPARE(gate.onResume(), Action::None);
    }
};

QTEST_GUILESS_MAIN(TestPower)
#include "tst_power.moc"
