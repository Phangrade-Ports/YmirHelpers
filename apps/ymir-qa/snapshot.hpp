#pragma once

#include "bundle.hpp"

#include <map>

namespace qa {

using Chunks = std::map<std::string, std::string>;

Chunks ReadSnapshot(Options &options);
void ApplySnapshot(ymir::Saturn &saturn, const Chunks &chunks, const Options &options);
void SaveSnapshots(ymir::Saturn &saturn, const Options &options, const std::string &headerHash);
void EncodeMachine(ymir::Saturn &saturn, ymir::savestate::SaveState &state, Chunks &chunks);
std::string EncodeNative(ymir::savestate::SaveState &state);

class PadSlice {
public:
    void Load(ymir::Saturn &saturn, const Options &options, const Chunks &chunks);
    void Step(uint32 frame);

private:
    void Report(ymir::peripheral::PeripheralReport &report);
    struct Event {
        uint32 index, vblank;
        uint16 buttons;
        uint8 axes[6];
    };
    std::vector<Event> events;
    size_t next = 0;
    uint16 buttons = 0;
};

} // namespace qa
