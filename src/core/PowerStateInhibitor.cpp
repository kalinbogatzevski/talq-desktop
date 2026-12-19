#include "core/PowerStateInhibitor.h"

#include <QDebug>
#include <QtGlobal>
#ifdef Q_OS_WIN
#  include <windows.h>
#endif

namespace talq {

int PowerStateInhibitor::s_holders = 0;

PowerStateInhibitor::~PowerStateInhibitor()
{
    // Release on the way out: a request left registered would keep the machine
    // awake for the rest of the process's life.
    update(false);
}

void PowerStateInhibitor::update(bool active)
{
    if (active == m_active) return;   // idempotent
    m_active = active;
    s_holders += active ? 1 : -1;
    // Only the first to hold and the last to let go change anything.
    if (s_holders == (active ? 1 : 0)) apply(active);
}

void PowerStateInhibitor::apply(bool active)
{
#ifdef Q_OS_WIN
    // ES_CONTINUOUS alone (the nobody-holds-it case) CLEARS any previous request
    // rather than adding one, which is exactly how the release works.
    EXECUTION_STATE es = ES_CONTINUOUS;
    if (active) es |= ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED;
    if (SetThreadExecutionState(es) == 0)
        qWarning() << "PowerStateInhibitor: SetThreadExecutionState failed";
    else
        qInfo() << "PowerStateInhibitor: system and display kept on =" << active;
#else
    Q_UNUSED(active);
#endif
}

} // namespace talq
