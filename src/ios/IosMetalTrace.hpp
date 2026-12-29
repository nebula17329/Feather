#pragma once

#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace gdopti::ios {

class MetalTrace {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr, std::fclose};
#ifdef GEODE_IS_ANDROID
    static constexpr auto name = "android-gles-trace.txt";
#else
    static constexpr auto name = "ios-metal-trace.txt";
#endif
public:
    void start(const std::filesystem::path& dir) {
        file_.reset(std::fopen((dir / name).string().c_str(), "wb"));
    }

    void line(std::string_view text) const {
        if (!file_) return;
        std::fwrite(text.data(), 1, text.size(), file_.get());
        std::fputc('\n', file_.get());
        std::fflush(file_.get());
    }

    static std::string tail(const std::filesystem::path& dir) {
        std::ifstream in(dir / name, std::ios::binary);
        std::string header, line;
        std::deque<std::string> recent;
        while (std::getline(in, line)) {
            if (line.starts_with("initSteps: enter") || line.starts_with("classify:") ||
                line.starts_with("budget=[") || line.starts_with("auto:") || line.starts_with("snap:")) {
                header += '\n' + line;
                continue;
            }
            if (recent.size() == 12) recent.pop_front();
            recent.push_back(std::move(line));
        }
        if (header.empty() && recent.empty()) return {};
        for (const auto& entry : recent) header += '\n' + entry;
        return std::string("\n") + name + header;
    }
};

}
