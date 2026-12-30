#include "emulator_thread.h"

#include <QElapsedTimer>
#include <QMutexLocker>

#include <algorithm>

EmulatorThread::EmulatorThread(std::unique_ptr<fb::Machine> machine, AudioSink audio, QObject *parent)
    : QThread(parent), machine_(std::move(machine)), audio_(std::move(audio))
{
}

EmulatorThread::~EmulatorThread()
{
    stop_ = true;
    wait();
}

void EmulatorThread::post(std::function<void(fb::Machine &)> work)
{
    QMutexLocker lock(&mutex_);
    posted_.push_back(std::move(work));
}

fb::Frame EmulatorThread::frame() const
{
    QMutexLocker lock(&mutex_);
    return frame_;
}

void EmulatorThread::runPosted()
{
    std::vector<std::function<void(fb::Machine &)>> work;
    {
        QMutexLocker lock(&mutex_);
        work.swap(posted_);
    }
    for (auto &w : work)
        w(*machine_);
}

int64_t EmulatorThread::clocksOwed(int64_t owed, qint64 elapsed, int speed)
{
    constexpr int64_t kMaxLag = fb::Machine::kClockHz / 10;  // give up catching up after this
    // The computer may have been asleep. Half an hour of nanoseconds would overflow below.
    elapsed = std::min<qint64>(elapsed, 60'000'000'000);
    owed += elapsed * fb::Machine::kClockHz / 1'000'000'000 * speed / 100;
    return std::min(owed, kMaxLag * std::max(1, speed / 100));
}

void EmulatorThread::run()
{
    constexpr int64_t kSlice = fb::Machine::kClockHz / 500;    // 2 ms
    constexpr qint64 kFrameNs = 15'000'000;                    // display updates, at most

    QElapsedTimer timer;
    timer.start();
    qint64 last = timer.nsecsElapsed(), lastFrame = last, lastReport = last;
    int64_t owed = 0;            // clocks the machine is behind real time
    int64_t reportClock = machine_->clock();
    unsigned shownFrame = machine_->video().frameCount();

    while (!stop_) {
        runPosted();
        const qint64 now = timer.nsecsElapsed();
        const int speed = speed_;

        if (paused_) {
            last = now;
            owed = 0;
            msleep(10);
        } else if (speed == 0) {
            machine_->run(kSlice * 4);
            last = now;
            owed = 0;
        } else {
            owed = clocksOwed(owed, now - last, speed);
            last = now;
            while (owed >= kSlice && !stop_) {
                const int64_t before = machine_->clock();
                machine_->run(kSlice);
                owed -= machine_->clock() - before;
            }
        }

        const std::vector<int16_t> samples = machine_->takeAudio();
        if (!samples.empty() && speed == 100)
            audio_(samples);

        if (now - lastFrame >= kFrameNs) {
            lastFrame = now;
            if (machine_->video().frameCount() != shownFrame) {
                shownFrame = machine_->video().frameCount();
                {
                    QMutexLocker lock(&mutex_);
                    frame_ = machine_->video().frame();
                }
                emit frameReady();
            }
            int drives = 0;
            for (int i = 0; i < 2; ++i)
                drives |= machine_->takeFloppyActivity(i) ? 1 << i : 0;
            drives |= machine_->takeHardDiskActivity() ? 4 : 0;
            drives |= machine_->takeCdActivity() ? 8 : 0;
            if (drives)
                emit diskActivity(drives);
        }
        if (now - lastReport >= 1'000'000'000) {
            const double clocks = double(machine_->clock() - reportClock);
            emit speedMeasured(clocks / fb::Machine::kClockHz * 1e9 / double(now - lastReport) * 100);
            lastReport = now;
            reportClock = machine_->clock();
        }
        if (!paused_ && speed != 0)
            msleep(2);
    }
    runPosted();  // what came just before the end still counts
}
