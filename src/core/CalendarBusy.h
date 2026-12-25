#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QXmlStreamReader>

// Is the calendar's "In a meeting" a real meeting, or only an all-day entry (a public holiday, a birthday)?
// The server does not tell the two apart. These read its CalDAV answers; the requests are in UserStatusManager.
namespace talq::calendarbusy {

inline const QString kCalendars = QStringLiteral("/remote.php/dav/calendars/");

inline QByteArray calendarsQuery()
{
    return "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\"><d:prop>"
           "<d:resourcetype/><c:schedule-calendar-transp/></d:prop></d:propfind>";
}

// Times in UTC, yyyyMMddTHHmmssZ.
inline QByteArray eventsQuery(const QByteArray &from, const QByteArray &to)
{
    return "<?xml version=\"1.0\"?><c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\"><d:prop>"
           "<c:calendar-data/></d:prop><c:filter><c:comp-filter name=\"VCALENDAR\"><c:comp-filter name=\"VEVENT\">"
           "<c:time-range start=\"" + from + "\" end=\"" + to + "\"/></c:comp-filter></c:comp-filter></c:filter></c:calendar-query>";
}

// The paths of the calendars that can make the user busy: not those marked "Never show me as busy".
// False: not an answer to calendarsQuery().
inline bool busyCalendars(const QByteArray &xml, QStringList *paths)
{
    paths->clear();
    QXmlStreamReader r(xml);
    QString href;
    bool calendar = false, transparent = false, any = false;
    while (!r.atEnd()) {
        r.readNext();
        if (r.isStartElement()) {
            if (r.name() == QLatin1String("response")) { href.clear(); calendar = transparent = false; any = true; }
            else if (r.name() == QLatin1String("href") && href.isEmpty()) href = r.readElementText();
            else if (r.name() == QLatin1String("calendar")) calendar = true;
            else if (r.name() == QLatin1String("transparent")) transparent = true;
        } else if (r.isEndElement() && r.name() == QLatin1String("response")) {
            const qsizetype at = href.indexOf(kCalendars);
            if (calendar && !transparent && at >= 0) paths->append(href.mid(at));
        }
    }
    return any && !r.hasError();
}

struct Events {
    bool allDay = false;   // an entry for whole days
    bool timed  = false;   // one with a time: a real meeting
};

// Adds the events of one iCalendar text that make the user busy.
inline void addEvents(QString ics, Events *found)
{
    ics.remove(QLatin1Char('\r'));
    ics.replace(QLatin1String("\n "), QString()).replace(QLatin1String("\n\t"), QString());   // folded lines
    bool inEvent = false, dated = false, wholeDay = false, counts = true;
    for (const QString &line : ics.split(QLatin1Char('\n'))) {
        const QString l = line.trimmed().toUpper();
        if (l == QLatin1String("BEGIN:VEVENT")) {
            inEvent = true; dated = wholeDay = false; counts = true;
        } else if (!inEvent) {
            continue;
        } else if (l == QLatin1String("END:VEVENT")) {
            inEvent = false;
            if (counts && dated) (wholeDay ? found->allDay : found->timed) = true;
        } else if (l.startsWith(QLatin1String("DTSTART:")) || l.startsWith(QLatin1String("DTSTART;"))) {
            dated = true;
            // A whole day is a date alone: "DTSTART;VALUE=DATE:20261225".
            wholeDay = !l.section(QLatin1Char(':'), -1).contains(QLatin1Char('T'));
        } else if (l == QLatin1String("TRANSP:TRANSPARENT") || l.startsWith(QLatin1String("X-NEXTCLOUD-OUT-OF-OFFICE"))) {
            counts = false;
        }
    }
}

// Adds the events of an answer to eventsQuery(). False: not such an answer.
inline bool addEventsOf(const QByteArray &xml, Events *found)
{
    QXmlStreamReader r(xml);
    bool answer = false;
    while (!r.atEnd()) {
        r.readNext();
        if (!r.isStartElement()) continue;
        if (r.name() == QLatin1String("multistatus")) answer = true;
        else if (r.name() == QLatin1String("calendar-data")) addEvents(r.readElementText(), found);
    }
    return answer && !r.hasError();
}

} // namespace talq::calendarbusy
