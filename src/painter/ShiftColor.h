#pragma once

// The ONE place a shift state becomes a colour, so the four surfaces that draw the chip (the
// sidebar's marker, the chat header's pill, the call screen's line, the colleague card) cannot
// disagree, and a state added later cannot fall through to "on shift" green in one of them.

#include "core/ShiftStatusLogic.h"
#include "painter/PainterTheme.h"

#include <QColor>

// Every state takes a colour, a neutral one included: a status mark with no colour reads as no
// data. Unknown is never drawn; it gets the on-shift green only so the function is total.
inline QColor shiftStateColor(const PainterTheme &th, talq::ShiftState state)
{
    switch (state) {
    case talq::ShiftState::OnBreak:     return th.amber;
    case talq::ShiftState::OffShift:    return th.textMuted;
    case talq::ShiftState::OutOfOffice: return th.outOfOffice;
    case talq::ShiftState::OnShift:
    case talq::ShiftState::Unknown:     break;
    }
    return th.online;
}
