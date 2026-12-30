// Runs the machine on its own thread and paces it against real time.
#pragma once

#include "core/machine.h"

#include <QImage>
#include <QMutex>
#include <QThread>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

class EmulatorThread : public QThread {
    Q_OBJECT

public:
    using AudioSink = std::function<void(const std::vector<int16_t> &)>;

    EmulatorThread(std::unique_ptr<fb::Machine> machine, AudioSink audio, QObject *parent = nullptr);
    ~EmulatorThread() override;

    // Queues work to run on the emulation thread, between time slices.
    void post(std::function<void(fb::Machine &)> work);

    void setPaused(bool paused) { paused_ = paused; }
    bool isPaused() const { return paused_; }
    void setSpeed(int percent) { speed_ = percent; }  // 0 = unlimited

    // Latest completed frame.
    fb::Frame frame() const;

    // How far behind real time a machine is, in clocks, `elapsed` nanoseconds after
    // it was `owed` clocks behind.
    static int64_t clocksOwed(int64_t owed, qint64 elapsed, int speed);

signals:
    void frameReady();
    // Once a second: achieved speed relative to a real machine.
    void speedMeasured(double percent);
    // Bits 0-1: floppy A/B, bit 2: hard disk, bit 3: CD-ROM, active since the last signal.
    void diskActivity(int drives);

protected:
    void run() override;

private:
    void runPosted();

    std::unique_ptr<fb::Machine> machine_;
    AudioSink audio_;
    mutable QMutex mutex_;
    std::vector<std::function<void(fb::Machine &)>> posted_;
    fb::Frame frame_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> paused_{false};
    std::atomic<int> speed_{100};
};
