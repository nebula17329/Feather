#include "AndroidGles.hpp"
#include "MemInfo.hpp"
#include "../ios/IosHardwareProbe.hpp"
#include <cctype>
#include <fstream>
#include <sstream>

namespace gdopti::ios {
namespace {
android::Memory memory() {
    std::ifstream file("/proc/meminfo");
    return android::parseMemInfo(file);
}
}

DeviceProfile deviceProfile() {
    static const DeviceProfile profile{memory().totalMiB, 0};
    return profile;
}
uint64_t availableMemoryMb() { return memory().availableMiB; }
uint32_t memoryWarningCount() { return 0; }

std::string androidAdapter() {
    const auto& gl = gdopti::gles::api();
    auto name = gl.vendor + " " + gl.renderer;
    for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    return name;
}

std::string hardwareProbeSummary() {
    const auto& gl = gdopti::gles::api();
    GLint texture = 0;
    if (gl.context) glGetIntegerv(GL_MAX_TEXTURE_SIZE, &texture);
    const auto ram = memory();
    std::ostringstream out;
    out << "Android " << sizeof(void*) * 8 << "-bit, RAM " << ram.totalMiB
        << " MiB, available " << ram.availableMiB << " MiB\nEGL " << gl.egl
        << ", " << gl.version << ", GLSL " << gl.shading
        << "\n" << gl.vendor << " | " << gl.renderer << ", maxTexture=" << texture
        << "\nVAO=" << (gl.coreVao ? "core" : gl.vao() ? "OES" : "unavailable")
        << " uintIndices=" << gl.wide << " packed_depth_stencil=" << gl.packedDepth
        << " depth24=" << gl.depth24 << '\n' << gdopti::gles::computeSummary();
    return out.str();
}
}
