/*
 * Meridian — rotator controller for the Green Heron RT-21.
 * Copyright (C) 2026 Andrew, K5PO
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "BoundedClose.h"

#include <QObject>
#include <QSemaphore>
#include <QString>
#include <QThread>

#include <atomic>
#include <memory>
#include <utility>

namespace Meridian {
namespace {

std::atomic<int> gAbandonedCloseCount{0};

} // namespace

bool closeOnWorker(QObject *obj, std::function<void(QObject *)> closeFn, int timeoutMs)
{
    if (!obj)
        return true;

    Q_ASSERT(obj->parent() == nullptr);
    Q_ASSERT(obj->thread() == QThread::currentThread());

    // Shared semaphore outlives this call if we time out and abandon the worker.
    auto done = std::make_shared<QSemaphore>(0);

    // Worker owns obj exclusively once moved; if closeFn unblocks later, the
    // worker still deletes obj and exits cleanly.
    QThread *worker = QThread::create([obj, fn = std::move(closeFn), done]() {
        if (fn)
            fn(obj);
        delete obj;
        done->release();
    });
    worker->setObjectName(QStringLiteral("meridian-serial-close"));

    // worker lives in the calling thread, so finished -> deleteLater is queued
    // back to the calling thread once the worker exits. Connect before start().
    QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);

    // Push affinity from the calling thread before the worker starts running.
    obj->moveToThread(worker);
    worker->start();

    if (done->tryAcquire(1, timeoutMs))
        return true;

    gAbandonedCloseCount.fetch_add(1, std::memory_order_relaxed);
    return false;
}

int abandonedCloseCount()
{
    return gAbandonedCloseCount.load(std::memory_order_relaxed);
}

} // namespace Meridian
