#include "snapshot.hpp"

#include <lz4.h>
#include <nlohmann/json.hpp>
#include <ymir/savestate/savestate.hpp>

#include <charconv>
#include <cstring>

#ifdef _WIN32
    #include <windows.h>

    #include <compressapi.h>
#endif

namespace qa {
using Json = nlohmann::json;

#pragma pack(push, 1)
struct Header {
    char magic[8];
    uint32 version;
    uint16 console, tier;
    uint32 base, span;
    uint64 rtc;
    uint32 count, flags;
    uint64 total, reserved[2];
};

struct Entry {
    char tag[8];
    uint32 version;
    uint16 compression, region;
    uint64 offset;
    uint32 stored, raw;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 64 && sizeof(Entry) == 32);

static std::string ReadFileBytes(const fs::path &path) {
    const auto size = fs::file_size(path);
    if (size > 64 * 1024 * 1024)
        throw std::runtime_error("QA file exceeds 64 MiB");
    std::string data(size, '\0');
    if (!std::ifstream(path, std::ios::binary).read(data.data(), size))
        throw std::runtime_error("Cannot read QA file");
    return data;
}

static auto Hash(std::string_view data) {
    return Sha256Bytes({reinterpret_cast<const uint8 *>(data.data()), data.size()});
}

static std::string Decode(const Entry &entry, std::string_view src) {
    if (entry.compression == 0 && src.size() == entry.raw)
        return std::string(src);
    std::string out(entry.raw, '\0');
    if (entry.compression == 1 &&
        LZ4_decompress_safe(src.data(), out.data(), static_cast<int>(src.size()), entry.raw) == entry.raw)
        return out;
#ifdef _WIN32
    if (entry.compression == 2) {
        DECOMPRESSOR_HANDLE decoder;
        if (CreateDecompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &decoder)) {
            SIZE_T size = 0;
            const bool ok =
                Decompress(decoder, const_cast<char *>(src.data()), src.size(), out.data(), out.size(), &size);
            CloseDecompressor(decoder);
            if (ok && size == out.size())
                return out;
        }
    }
#endif
    throw std::runtime_error("Invalid or unsupported snapshot compression");
}

static uint32 Address(const Json &value) {
    auto str = value.get<std::string>();
    uint32 address;
    const auto end = str.data() + str.size();
    if (str.starts_with("0x")) {
        auto [p, ec] = std::from_chars(str.data() + 2, end, address, 16);
        if (ec == std::errc{} && p == end)
            return address;
    }
    throw std::runtime_error("Invalid META range address");
}

Chunks ReadSnapshot(Options &o) {
    if (o.snapshot.empty())
        return {};
    const auto file = ReadFileBytes(o.snapshot);
    if (file.size() < sizeof(Header) + 32)
        throw std::runtime_error("Truncated QASNAP01");
    Header h;
    std::memcpy(&h, file.data(), sizeof(h));
    if (std::memcmp(h.magic, "QASNAP01", 8) || h.version != 1 || h.console != 5 || h.tier != 1 || h.span ||
        h.total != file.size() || !h.count || h.count > 256)
        throw std::runtime_error("Expected QASNAP01 v1 Saturn machine snapshot");
    const std::string_view data(file.data(), file.size() - 32);
    if (std::memcmp(Hash(data).data(), file.data() + data.size(), 32))
        throw std::runtime_error("Snapshot SHA-256 mismatch");

    const auto first = sizeof(h) + h.count * sizeof(Entry);
    if (first > data.size())
        throw std::runtime_error("Truncated snapshot directory");
    Chunks chunks;
    std::vector<std::pair<uint64, uint64>> regions;
    uint64 decoded = 0;
    for (uint32 i = 0; i < h.count; ++i) {
        Entry e;
        std::memcpy(&e, data.data() + sizeof(h) + i * sizeof(e), sizeof(e));
        const auto end = std::find(std::begin(e.tag), std::end(e.tag), '\0');
        std::string tag(e.tag, end);
        if (tag.empty() || std::any_of(end, std::end(e.tag), [](char c) { return c != 0; }) || chunks.contains(tag) ||
            e.version != 1 || !e.raw || !e.stored || e.offset % 16 || e.offset < first || e.offset > data.size() ||
            e.stored > data.size() - e.offset || (decoded += e.raw) > 64 * 1024 * 1024)
            throw std::runtime_error("Invalid snapshot directory entry " + tag);
        for (auto [a, b] : regions)
            if (a < e.offset + e.stored && e.offset < b)
                throw std::runtime_error("Overlapping snapshot chunks");
        regions.emplace_back(e.offset, e.offset + e.stored);
        chunks.emplace(tag, Decode(e, data.substr(e.offset, e.stored)));
    }
    if (!chunks.contains("META") || chunks.at("META").size() > 65536)
        throw std::runtime_error("Missing or oversized META");
    const auto meta = Json::parse(chunks.at("META"));
    if (!meta.is_object() || !meta.at("base_vblank").is_number_unsigned() || meta.at("base_vblank") != h.base ||
        !meta.at("rtc_seed").is_number_unsigned() || h.rtc > INT64_MAX || meta.value("tier", 1) != 1 ||
        meta.value("ram_byte_order", "big") != "big" ||
        meta.value("schema", "phangrade.qa_snapshot.v1") != "phangrade.qa_snapshot.v1")
        throw std::runtime_error("Inconsistent snapshot META");
    o.qa_base_vblank = h.base;
    o.rtc = h.rtc ? h.rtc : meta.at("rtc_seed").get<uint64>();
    if (o.rtc > INT64_MAX || o.frames > UINT32_MAX - h.base)
        throw std::runtime_error("Invalid snapshot timeline");
    o.tcCall = meta.value("safe_point", "") == "tc_call";
    o.discHash = meta.value("disc_header_sha256", "");
    auto ranges = meta.value("ignore_ram_ranges", Json::array());
    if (!ranges.is_array() || ranges.size() > 256)
        throw std::runtime_error("Invalid META ignore_ram_ranges");
    for (const auto &pair : ranges) {
        if (!pair.is_array() || pair.size() != 2 || Address(pair[0]) > Address(pair[1]))
            throw std::runtime_error("Invalid META range");
        o.ranges.emplace_back(Address(pair[0]), Address(pair[1]));
    }
    if (!chunks.contains("YMS0")) {
        for (auto tag : {"CPU0", "CPU1", "RAM0", "RAM1", "VRAM", "ARAM", "AUD0", "MMIO"})
            if (!chunks.contains(tag))
                throw std::runtime_error(fmt::format("Missing machine chunk {}", tag));
        const auto ipl = std::pair{0x06000200u, 0x060003ffu};
        if (std::find(o.ranges.begin(), o.ranges.end(), ipl) == o.ranges.end()) {
            o.ranges.push_back(ipl);
            ranges.push_back({"0x06000200", "0x060003ff"});
        }
    }
    o.ignored = ranges.dump();
    return chunks;
}

static void WriteSnapshot(const fs::path &path, uint32 frame, uint64 rtc, const Chunks &chunks) {
    Header h{{'Q', 'A', 'S', 'N', 'A', 'P', '0', '1'}, 1, 5, 1, frame, 0, rtc, static_cast<uint32>(chunks.size()), 1};
    std::string file(sizeof(h) + chunks.size() * sizeof(Entry), '\0');
    size_t cursor = sizeof(h);
    for (const auto &[tag, bytes] : chunks) {
        const auto size = static_cast<uint32>(bytes.size());
        Entry e{{}, 1, 0, static_cast<uint16>(tag == "RAM1"), file.size(), size, size};
        tag.copy(e.tag, sizeof(e.tag));
        std::memcpy(file.data() + cursor, &e, sizeof(e));
        cursor += sizeof(e);
        file += bytes;
        file.resize((file.size() + 15) & ~size_t{15});
    }
    h.total = file.size() + 32;
    std::memcpy(file.data(), &h, sizeof(h));
    auto digest = Hash(file);
    file.append(reinterpret_cast<const char *>(digest.data()), digest.size());
    Save(path, file);
}

void SaveSnapshots(ymir::Saturn &saturn, const Options &o, const std::string &hash) {
    if (o.saveNative.empty() && o.saveMachine.empty())
        return;
    auto state = std::make_unique<ymir::savestate::SaveState>();
    saturn.SaveState(*state);
    const auto frame = o.qa_base_vblank + o.frames;
    const auto rtc = state->smpc.rtcTimestamp;
    const Json meta{{"schema", "phangrade.qa_snapshot.v1"},
                    {"console", "saturn_sh2"},
                    {"tier", 1},
                    {"base_vblank", frame},
                    {"rtc_seed", rtc},
                    {"disc_header_sha256", hash},
                    {"game_id", saturn.GetCDInterface().GetDiscHeader().productNumber},
                    {"ram_byte_order", "big"},
                    {"ignore_ram_ranges", Json::array({{"0x06000200", "0x060003ff"}})},
                    {"safe_point", "vblank_top"}};
    if (!o.saveNative.empty())
        WriteSnapshot(o.saveNative, frame, rtc, {{"META", meta.dump()}, {"YMS0", EncodeNative(*state)}});
    if (!o.saveMachine.empty()) {
        Chunks chunks{{"META", meta.dump()}};
        EncodeMachine(saturn, *state, chunks);
        WriteSnapshot(o.saveMachine, frame, rtc, chunks);
    }
}

void PadSlice::Load(ymir::Saturn &saturn, const Options &o, const Chunks &chunks) {
    if (o.input.empty() && !chunks.contains("PADS"))
        return;
    const auto bytes = o.input.empty() ? chunks.at("PADS") : ReadFileBytes(o.input);
    std::string_view data(bytes);
    if (!data.starts_with("PORTREC1"))
        throw std::runtime_error("Expected PORTREC1 input slice");
    data.remove_prefix(8);
    auto section = [&]() {
        uint32 n;
        if (data.size() < sizeof(n))
            throw std::runtime_error("Missing PORTREC1 section");
        std::memcpy(&n, data.data(), sizeof(n));
        data.remove_prefix(sizeof(n));
        if (n > data.size())
            throw std::runtime_error("Truncated PORTREC1 section");
        auto result = data.substr(0, n);
        data.remove_prefix(n);
        return result;
    };
    section(); // recording description
    auto pads = section();
    static_assert(sizeof(Event) == 16);
    if (pads.size() % sizeof(Event))
        throw std::runtime_error("Invalid PORTREC1 pad events");
    events.resize(pads.size() / sizeof(Event));
    if (!events.empty())
        std::memcpy(events.data(), pads.data(), pads.size());
    if (!std::is_sorted(events.begin(), events.end(), [](auto &a, auto &b) { return a.vblank < b.vblank; }))
        throw std::runtime_error("Unordered PORTREC1 pad events");
    saturn.SMPC.GetPeripheralPort1().SetPeripheralReportCallback(
        util::MakeClassMemberOptionalCallback<&PadSlice::Report>(this));
}

void PadSlice::Step(uint32 frame) {
    while (next < events.size() && events[next].vblank <= frame) {
        const auto &event = events[next++];
        buttons = event.buttons;
        if (event.axes[2] >= 128)
            buttons |= 1u << 14;
        if (event.axes[3] >= 128)
            buttons |= 1u << 15;
    }
}

void PadSlice::Report(ymir::peripheral::PeripheralReport &report) {
    using enum ymir::peripheral::Button;
    static constexpr std::array map{C, B, A, Start, Up, Down, Left, Right, Z, Y, X, None, None, None, L, R};
    uint16 pressed = 0;
    for (size_t i = 0; i < map.size(); ++i)
        if (buttons & (1u << i))
            pressed |= static_cast<uint16>(map[i]);
    report.report.controlPad.buttons = static_cast<ymir::peripheral::Button>(~pressed);
}

} // namespace qa
