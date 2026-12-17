/*
 * Meridian — rotator controller for the Green Heron RT-21.
 * Copyright (C) 2026 Andrew, K5PO
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

// Sleep and wake bookkeeping for one driver. Pure logic, so it is testable
// without Windows power messages.

#pragma once

namespace Meridian {

class PowerGate {
public:
    enum class Action { None, CloseLink, Reconnect };

    static constexpr int kResumeDelayMs = 4000;

    Action onSuspend(bool linkWanted)
    {
        if (m_suspended)
            return Action::None;
        m_suspended = true;
        m_wantedBeforeSuspend = linkWanted;
        return linkWanted ? Action::CloseLink : Action::None;
    }

    Action onResume()
    {
        if (!m_suspended)
            return Action::None;
        m_suspended = false;
        const bool shouldReconnect = m_wantedBeforeSuspend;
        m_wantedBeforeSuspend = false;
        return shouldReconnect ? Action::Reconnect : Action::None;
    }

    void cancel()
    {
        m_suspended = false;
        m_wantedBeforeSuspend = false;
    }

    bool suspended() const { return m_suspended; }

private:
    bool m_suspended = false;
    bool m_wantedBeforeSuspend = false;
};

} // namespace Meridian
