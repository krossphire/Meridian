/*
 * Meridian — rotator controller for the Green Heron RT-21.
 * Copyright (C) 2026 Andrew, K5PO
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <functional>

class QObject;

namespace Meridian {

// Moves a parentless QObject owned by the calling thread to a dedicated worker
// thread, runs closeFn(obj) and deletes obj there, and waits up to timeoutMs.
// Returns true if closeFn + delete finished in time; returns false on timeout,
// abandoning obj and the worker thread (the caller must never touch obj again).
// A null obj returns true immediately.
bool closeOnWorker(QObject *obj, std::function<void(QObject *)> closeFn, int timeoutMs);

int abandonedCloseCount();

} // namespace Meridian
