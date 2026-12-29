#pragma once
#include "recorder.h"
#include "platform.h"
#include <array>
#include <deque>
#include <memory>
#include <mutex>
#include <span>

namespace rec {
constexpr int sampleRate = 48000;
constexpr int chunkFrames = 480; // 每块 10 毫秒，立体声
using AudioBlock = std::array<int16_t, chunkFrames * 2>;

// 所有音源按同一时钟定位。时间线上没有数据的区间补静音，不能把后面的声音提前。
class Track {
    struct Part { int64_t offset; std::vector<int16_t> data; };
    std::deque<Part> parts;
    std::vector<std::vector<int16_t>> spare;
    int64_t next = -1;
    std::mutex lock;
public:
    void add(int64_t offset, std::span<const int16_t> data);
    void read(int64_t offset, std::span<int16_t> output);
};
void mix(std::span<int16_t> a, std::span<const int16_t> b);

class Audio {
    struct Impl;
    std::unique_ptr<Impl> state;
public:
    Audio(const Options& cfg, Progress& progress, WindowsFeatures system=windowsFeatures());
    ~Audio();
    bool ready() const;
    void waitReady();
    void start(int64_t origin);
    void block(int64_t offset, std::span<int16_t> output);
    void finish();
    bool endpointOnly() const;
    bool silent() const;
};
}
