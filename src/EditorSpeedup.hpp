#pragma once

#include <cstdint>

class LevelEditorLayer;

namespace feather::editor {
bool enabled(LevelEditorLayer* editor);
void configureVisibility(bool enabled);
void useNativeViewportForComparison(bool native);

inline bool matchesNativeCode(uintptr_t address, uintptr_t end, uint64_t expected) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(address);
    uint64_t hash = 0xcbf29ce484222325ull;
    for (uintptr_t i = 0; i < end - address; ++i) {
        hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    }
    return hash == expected;
}
}
