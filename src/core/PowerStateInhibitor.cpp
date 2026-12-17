#include "core/PowerStateInhibitor.h"

#include <QDebug>
#include <QtGlobal>
#ifdef Q_OS_WIN
#  include <windows.h>
#endif

namespace talq {

PowerStateInhibitor::~PowerStateInhibitor()
{
    // Release on the way out: a request left registered would keep the machine
    // awake for the rest of the process's life.
    if (m_inCall) apply(false);
}

void PowerStateInhibitor::update(bool inCall)
{
    if (inCall == m_inCall) return;   // idempotent
    apply(inCall);
    m_inCall = inCall;
}

void PowerStateInhibitor::apply(bool inCall)
{
#ifdef Q_OS_WIN
    // ES_CONTINUOUS alone (the not-in-a-call case) CLEARS any previous request
    // rather than adding one, which is exactly how the release works.
    EXECUTION_STATE es = ES_CONTINUOUS;
    if (inCall) es |= ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED;
    if (SetThreadExecutionState(es) == 0)
        qWarning() << "PowerStateInhibitor: SetThreadExecutionState failed";
    else
        qInfo() << "PowerStateInhibitor: system and display kept on =" << inCall;
#else
    Q_UNUSED(inCall);
#endif
}

} // namespace talq
