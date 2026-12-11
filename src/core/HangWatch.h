#pragma once
// HangWatch: says in the log what happened when the GUI thread stopped
// answering for a while (#200, 2026-12-10: a call lost 38 s of its 1 Hz
// [MEDIA] tick in 20 gaps and nothing in the log said why).
//
// The GUI thread stamps a heartbeat every 250 ms from a QTimer. A thread of
// its own looks at that stamp every 250 ms. When the stamp is older than
// 1.5 s a hang has begun; when it moves again the hang is over and ONE line
// is logged:
//
//   [HANG] GUI thread did not run for 6140 ms | its own CPU 5980 ms (97%):
//          busy on the GUI thread | process CPU 6400 ms | page faults +120 |
//          watcher woke up to 40 ms late | working set 612 MB | system memory 71%
//
// How to read it:
//   - GUI thread CPU close to the hang's length: the GUI thread was BUSY
//     (a long computation or a slow layout on it).
//   - GUI thread CPU near zero: it was BLOCKED, waiting on a lock, a
//     synchronous call, a driver or the disk.
//   - The watcher itself woke up very late as well: the whole process or
//     machine was stalled (paging, a driver, power), not TalQ's GUI code.
//     Many page faults and a high system memory load point at paging.
// A hang longer than a minute in which the watcher was late too is most
// likely the machine sleeping; it is labelled so.
//
// Windows only (thread and process times come from the Win32 API); a no-op
// elsewhere. Start it once the main window exists: the start-up warm-up
// blocks the GUI thread on purpose and is not a hang.

#include <QObject>
#include <QTimer>
#include <QDebug>
#include <atomic>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <mutex>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#endif

class HangWatch : public QObject
{
public:
    explicit HangWatch(QObject *parent = nullptr) : QObject(parent) {}
    ~HangWatch() override { stop(); }

    // Call on the GUI thread.
    void start()
    {
#ifdef Q_OS_WIN
        if (m_thread.joinable())
            return;
        m_guiThread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
        beat();
        connect(&m_beatTimer, &QTimer::timeout, this, [this]() { beat(); });
        m_beatTimer.start(kBeatMs);
        m_thread = std::thread([this]() { watch(); });
#endif
    }

    void stop()
    {
#ifdef Q_OS_WIN
        m_beatTimer.stop();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_wake.notify_all();
        if (m_thread.joinable())
            m_thread.join();
        if (m_guiThread) {
            CloseHandle(m_guiThread);
            m_guiThread = nullptr;
        }
#endif
    }

private:
    static constexpr int kBeatMs = 250;
    static constexpr int kHangMs = 1500;
    using Clock = std::chrono::steady_clock;

    static qint64 nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
    }

    void beat() { m_lastBeatMs.store(nowMs(), std::memory_order_relaxed); }

#ifdef Q_OS_WIN
    static qint64 fileTimeMs(const FILETIME &ft)
    {
        ULARGE_INTEGER u;
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        return qint64(u.QuadPart / 10000);   // 100 ns units
    }

    // CPU time (kernel + user) of one thread or of the process, in ms; -1 if unknown.
    qint64 guiThreadCpuMs() const
    {
        FILETIME c, e, k, u;
        if (!m_guiThread || !GetThreadTimes(m_guiThread, &c, &e, &k, &u))
            return -1;
        return fileTimeMs(k) + fileTimeMs(u);
    }
    static qint64 processCpuMs()
    {
        FILETIME c, e, k, u;
        if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
            return -1;
        return fileTimeMs(k) + fileTimeMs(u);
    }

    struct Sample {
        qint64 guiCpu = -1, procCpu = -1;
        qint64 pageFaults = -1;
    };
    Sample sample() const
    {
        Sample s;
        s.guiCpu = guiThreadCpuMs();
        s.procCpu = processCpuMs();
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
            s.pageFaults = qint64(pmc.PageFaultCount);
        return s;
    }

    void watch()
    {
        bool inHang = false;
        qint64 hangFromMs = 0;     // the last beat before the hang
        qint64 maxWakeLateMs = 0;  // how late this thread itself woke during the hang
        Sample atStart;
        qint64 expectWakeMs = nowMs() + kBeatMs;

        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            if (m_wake.wait_for(lock, std::chrono::milliseconds(kBeatMs), [this]() { return m_stopping; }))
                return;
            const qint64 now = nowMs();
            const qint64 wakeLate = qMax<qint64>(0, now - expectWakeMs);
            expectWakeMs = now + kBeatMs;
            const qint64 lastBeat = m_lastBeatMs.load(std::memory_order_relaxed);
            const qint64 silent = now - lastBeat;

            if (!inHang) {
                if (silent > kHangMs) {
                    // Counters taken now, about 1.5 s into the hang: the line
                    // below adds what was spent before this point by scaling.
                    inHang = true;
                    hangFromMs = lastBeat;
                    maxWakeLateMs = wakeLate;
                    atStart = sample();
                    m_sampledAtMs = now;
                }
                continue;
            }
            maxWakeLateMs = qMax(maxWakeLateMs, wakeLate);
            if (silent > kHangMs)
                continue;   // still hanging

            // The GUI thread beat again: the hang lasted from hangFromMs to lastBeat.
            inHang = false;
            const qint64 hangMs = lastBeat - hangFromMs;
            const Sample end = sample();
            const qint64 measuredMs = qMax<qint64>(1, now - m_sampledAtMs);
            QString gui, proc, faults;
            if (atStart.guiCpu >= 0 && end.guiCpu >= 0) {
                const qint64 cpu = end.guiCpu - atStart.guiCpu;
                const int pct = int(qMin<qint64>(100, cpu * 100 / measuredMs));
                gui = QStringLiteral("its own CPU %1 ms of the %2 ms watched (%3%): %4")
                          .arg(cpu).arg(measuredMs).arg(pct)
                          .arg(pct >= 60 ? QStringLiteral("busy on the GUI thread")
                                         : pct <= 15 ? QStringLiteral("blocked, waiting")
                                                     : QStringLiteral("partly busy"));
            } else {
                gui = QStringLiteral("its own CPU unknown");
            }
            if (atStart.procCpu >= 0 && end.procCpu >= 0)
                proc = QStringLiteral(" | process CPU %1 ms").arg(end.procCpu - atStart.procCpu);
            if (atStart.pageFaults >= 0 && end.pageFaults >= 0)
                faults = QStringLiteral(" | page faults +%1").arg(end.pageFaults - atStart.pageFaults);

            PROCESS_MEMORY_COUNTERS pmc;
            const qint64 wsMb = GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))
                                    ? qint64(pmc.WorkingSetSize / (1024 * 1024)) : -1;
            MEMORYSTATUSEX ms;
            ms.dwLength = sizeof(ms);
            const int sysLoad = GlobalMemoryStatusEx(&ms) ? int(ms.dwMemoryLoad) : -1;

            QString note;
            if (maxWakeLateMs > 1000)
                note = hangMs > 60000 ? QStringLiteral(" | the watcher stalled too: most likely the machine slept")
                                      : QStringLiteral(" | the watcher stalled too: the whole process or machine stopped");
            qWarning().noquote()
                << QStringLiteral("[HANG] GUI thread did not run for %1 ms | %2%3%4 | watcher woke up to %5 ms late"
                                  " | working set %6 MB | system memory %7%%8")
                       .arg(hangMs).arg(gui, proc, faults).arg(maxWakeLateMs)
                       .arg(wsMb).arg(sysLoad).arg(note);
        }
    }

    HANDLE m_guiThread = nullptr;
    qint64 m_sampledAtMs = 0;
#endif

    QTimer m_beatTimer;
    std::atomic<qint64> m_lastBeatMs{0};
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_stopping = false;
};
