#pragma once

#include <ymir/sys/saturn.hpp>

#include <fmt/format.h>

#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

namespace qa {

namespace fs = std::filesystem;
using namespace ymir::vdp;

static_assert(std::endian::native == std::endian::little);

struct Options {
    fs::path root, bios, disc, snapshot, input, saveMachine, saveNative;
    uint32 qa_base_vblank = 0;
    uint64 rtc = 946684800;
    std::string discHash, ignored = "[]";
    std::vector<std::pair<uint32, uint32>> ranges;
    bool tcCall = false;
    uint32 frames = 0, interval = 0, pass = 0;
    bool deltas = false, audio = false, draws = false;
};

inline std::ofstream Output(const fs::path &path) {
    std::ofstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.open(path, std::ios::binary);
    return file;
}

inline void Save(const fs::path &path, std::string_view data) {
    auto file = Output(path);
    file << data;
    file.close();
}

std::array<uint8, 32> Sha256Bytes(std::span<const uint8> bytes);
std::string Sha256(std::span<const uint8> bytes);
uint64 Digest(const void *data, size_t bytes);

class Simulation {
public:
    explicit Simulation(const Options &options);
    void Sample(sint16 left, sint16 right);
    void EndFrame(const ymir::Saturn &saturn, uint32 frame);
    void Finish(const fs::path &root);

    // One PRAM4K01 packet per vblank. Leave the address gap zero in the initial
    // hash table so base + page * 4096 identifies either bank on the SH-2 bus.
    static constexpr uint32 low = 0x00200000, high = 0x06000000;
    static constexpr uint32 pageSize = 4096, bankSize = 1 << 20;
    static constexpr uint32 pageCount = (high + bankSize - low) / pageSize;
    uint64 samples = 0;

private:
    std::ofstream digests, pages, deltas, wav, pcm;
    std::vector<uint64> hashes = std::vector<uint64>(pageCount);
    std::vector<sint16> audio;
    const Options &options;
};

class Video {
public:
    Video(const Options &options, SoftwareVDPRenderer &renderer);
    void BeginFrame(uint32 frame);
    void EndFrame();
    void Finish();

    std::vector<uint32> captures;
    uint64 totalDraws = 0;

private:
    void Draw(const VDPState &state, uint32 address, std::span<const CoordS32> vertices);
    void BeginLine(uint32 y, uint32 width, uint32 height);
    void LayerLine(uint32 layer, uint32 y, std::span<const Color888> colors, std::span<const uint8> priorities,
                   std::span<const SpriteData::Special> special);
    void FrameComplete(uint32 *pixels, uint32 width, uint32 height);
    void Passes(std::span<const uint32> composite, uint32 width, uint32 height);

    const Options &options;
    SoftwareRendererCallbacks &callbacks;
    uint32 frame = 0, draw = 0;
    uint32 layerWidth = 0, layerHeight = 0;
    bool capture = false, received = false;
    std::ofstream draws;
    std::array<std::vector<uint32>, 6> layers;
};

} // namespace qa
