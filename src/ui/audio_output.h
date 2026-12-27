// Plays the PC speaker through the default sound device. Compiles to a silent
// stub when Qt Multimedia is not available.
#pragma once

#include <QObject>

#include <cstdint>
#include <memory>
#include <vector>

class AudioOutput : public QObject {
    Q_OBJECT

public:
    explicit AudioOutput(QObject *parent = nullptr);
    ~AudioOutput() override;

    void write(const std::vector<int16_t> &samples);  // any thread
    void setMuted(bool muted);

private:
    struct Private;
    std::unique_ptr<Private> d_;
};
