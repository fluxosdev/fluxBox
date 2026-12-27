#include "audio_output.h"

#ifdef FLUXBOX_AUDIO

#include "core/speaker.h"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QIODevice>
#include <QMediaDevices>
#include <QMutex>

#include <algorithm>
#include <cstring>
#include <deque>

namespace {

// Mono 16-bit samples from the emulator, pulled by the audio device.
class SampleQueue : public QIODevice {
public:
    void push(const std::vector<int16_t> &samples)
    {
        QMutexLocker lock(&mutex_);
        queue_.insert(queue_.end(), samples.begin(), samples.end());
        // Never let latency build up: beyond 150 ms, drop back to 60 ms.
        if (queue_.size() > fb::Speaker::kSampleRate * 15 / 100)
            queue_.erase(queue_.begin(), queue_.end() - fb::Speaker::kSampleRate * 6 / 100);
    }

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override { return 1 << 16; }

protected:
    qint64 readData(char *data, qint64 maxBytes) override
    {
        QMutexLocker lock(&mutex_);
        const size_t wanted = size_t(maxBytes) / sizeof(int16_t);
        for (size_t i = 0; i < wanted; ++i) {
            if (!queue_.empty()) {
                last_ = queue_.front();
                queue_.pop_front();
            } else {
                last_ = int16_t(last_ * 63 / 64);  // underrun: fade out, no click
            }
            std::memcpy(data + i * sizeof last_, &last_, sizeof last_);
        }
        return qint64(wanted * sizeof(int16_t));
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QMutex mutex_;
    std::deque<int16_t> queue_;
    int16_t last_ = 0;
};

} // namespace

struct AudioOutput::Private {
    SampleQueue queue;
    std::unique_ptr<QAudioSink> sink;
};

AudioOutput::AudioOutput(QObject *parent) : QObject(parent), d_(std::make_unique<Private>())
{
    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    QAudioFormat format;
    format.setSampleRate(fb::Speaker::kSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    if (device.isNull() || !device.isFormatSupported(format))
        return;
    d_->queue.open(QIODevice::ReadOnly);
    d_->sink = std::make_unique<QAudioSink>(device, format);
    d_->sink->setBufferSize(fb::Speaker::kSampleRate / 20 * int(sizeof(int16_t)));
    d_->sink->start(&d_->queue);
}

AudioOutput::~AudioOutput()
{
    if (d_->sink)
        d_->sink->stop();
}

void AudioOutput::write(const std::vector<int16_t> &samples)
{
    if (d_->sink)
        d_->queue.push(samples);
}

void AudioOutput::setMuted(bool muted)
{
    if (d_->sink)
        d_->sink->setVolume(muted ? 0.0 : 1.0);
}

#else

struct AudioOutput::Private {};
AudioOutput::AudioOutput(QObject *parent) : QObject(parent) {}
AudioOutput::~AudioOutput() = default;
void AudioOutput::write(const std::vector<int16_t> &) {}
void AudioOutput::setMuted(bool) {}

#endif
