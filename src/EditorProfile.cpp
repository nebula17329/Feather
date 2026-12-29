#include "LoadProfile.hpp"
#include "EditorSpeedup.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/EditButtonBar.hpp>
#include <Geode/binding/GameToolbox.hpp>
#include <Geode/binding/GJSpriteColor.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/CCTextureAtlas.hpp>
#include <Geode/modify/DrawGridLayer.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/ZipUtils.hpp>

#include <bcrypt.h>
#include <libdeflate.h>
#include <array>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <numeric>

using namespace geode::prelude;
using gdopti::load::Clock;
using gdopti::load::Timer;
using gdopti::load::milliseconds;

namespace {
bool requested() {
    static const bool enabled = [] {
        if (!Mod::get()->getLaunchFlag("profile-editor") ||
            !Mod::get()->getLaunchArgument("editor-level")) return false;
        std::array<wchar_t, MAX_PATH> path{};
        const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        return size && size < path.size() && std::wstring_view(path.data(), size).ends_with(
            L"\\GD Test\\GeometryDash-GD-Opti.exe");
    }();
    return enabled;
}

void enableProfile(auto& modification, bool enabled = requested()) {
    if (!enabled) for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
}

bool pixelsRequested() {
    return requested() && Mod::get()->getLaunchFlag("editor-pixels");
}

struct OpenTimes {
    double init = 0;
    double decompress = 0;
    double create = 0;
    double layers = 0;
    double sections = 0;
    double groups = 0;
    double special = 0;
    double factory = 0;
    double ui = 0;
    double createMenu = 0;
    double moveMenu = 0;
};

struct Frame {
    double visibility = 0;
    double editorDraw = 0;
    double grid = 0;
    double batch = 0;
    double batchDraw = 0;
    double atlasDraw = 0;
    uint64_t activeObjects = 0;
};

constexpr std::array zooms{1.f, 0.5f, 0.2f, 0.1f};
constexpr int warmup = 16;
constexpr int frames = 120;
struct Run {
    LevelEditorLayer* editor = nullptr;
    CCPoint focus;
    size_t zoom = 0;
    int frame = 0;
    Frame parts;
    std::array<double, frames> intervals{};
    Clock::time_point previous;
    std::string preparedSave;
    std::string serializedDigest;
    size_t serializedSize = 0;
    double startPlaytest = 0;
    bool playing = false;
    int mutation = 0;
    GameObject* object = nullptr;
    CCPoint originalPosition;
    CCPoint movedPosition;
    bool originalPreview = false;
    short originalLayer = -1;
    bool captureFailed = false;
    std::string capture;
};

thread_local LevelEditorLayer* opening = nullptr;
thread_local OpenTimes openTimes;
thread_local bool decompressing = false;
thread_local Frame* frameParts = nullptr;
Run run;

std::string sha256(std::string_view value);

bool captureEditorFrame(std::string_view name) {
    std::array<GLint, 4> viewport{};
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    const auto [x, y, width, height] = viewport;
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) return false;
    const auto size = static_cast<size_t>(width) * height * 3;
    std::vector<char> pixels(size);
    GLint alignment = 0, buffer = 0;
    glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    glGetIntegerv(GL_READ_BUFFER, &buffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_BACK);
    glReadPixels(x, y, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    glReadBuffer(static_cast<GLenum>(buffer));
    glPixelStorei(GL_PACK_ALIGNMENT, alignment);

    std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>
        compressor(libdeflate_alloc_compressor(1), libdeflate_free_compressor);
    if (!compressor) return false;
    std::vector<char> packed(libdeflate_gzip_compress_bound(compressor.get(), size));
    const auto compressed = libdeflate_gzip_compress(compressor.get(), pixels.data(), size,
                                                    packed.data(), packed.size());
    if (!compressed) return false;
    const auto folder = std::filesystem::path(Mod::get()->getSaveDir().native()) / "editor-visuals";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) return false;
    const auto filename = fmt::format("{}-{}.rgb.gz", GetCurrentProcessId(), name);
    std::ofstream output(folder / filename, std::ios::binary);
    output.write(packed.data(), static_cast<std::streamsize>(compressed));
    output.close();
    if (!output) return false;
    log::info("Editor pixels: case={} width={} height={} sha256={}", name, width, height,
              sha256(std::string_view(pixels.data(), size)));
    return true;
}

template<class Decompress>
std::string profileDecompression(Decompress&& decompress) {
    if (!opening || decompressing) return decompress();
    decompressing = true;
    Timer timer(&openTimes.decompress);
    auto result = decompress();
    decompressing = false;
    return result;
}

std::string sha256(std::string_view value) {
    if (value.empty() || value.size() > ULONG_MAX) return {};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
    std::array<unsigned char, 32> digest{};
    const auto status = BCryptHash(algorithm, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(value.data())), static_cast<ULONG>(value.size()),
        digest.data(), static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) return {};
    return fmt::format("{:02x}", fmt::join(digest, ""));
}

CCPoint objectPosition(GameObject* object) {
    return {static_cast<float>(object->m_positionX), static_cast<float>(object->m_positionY)};
}

bool exerciseMutation() {
    auto& editor = *run.editor;
    auto* ui = editor.m_editorUI;
    const auto samePosition = [](const CCPoint& left, const CCPoint& right) {
        return std::abs(left.x - right.x) < 0.02f && std::abs(left.y - right.y) < 0.02f;
    };
    const auto capture = [](const char* name) {
        if (pixelsRequested()) run.capture = name;
    };
    switch (run.mutation) {
        case 0: {
            run.originalPreview = editor.m_previewMode;
            run.originalLayer = editor.m_currentLayer;
            editor.m_currentLayer = -1;
            const float zoom = 0.1f;
            ui->updateZoom(zoom);
            const auto center = CCDirector::get()->getWinSize() * 0.5f;
            editor.m_objectLayer->setPosition({center.width - zoom * run.focus.x, center.height - zoom * run.focus.y});
            double closest = std::numeric_limits<double>::infinity();
            for (auto* object : CCArrayExt<GameObject*>(editor.m_objects)) {
                if (object->m_isTrigger || object->m_editorLayer != 0) continue;
                const auto dx = object->m_positionX - run.focus.x, dy = object->m_positionY - run.focus.y;
                const auto distance = dx * dx + dy * dy;
                if (distance < closest) {
                    closest = distance;
                    run.object = object;
                }
            }
            if (!run.object) return false;
            run.originalPosition = objectPosition(run.object);
            return true;
        }
        case 1:
            ui->selectObject(run.object, true);
            capture("selected");
            return run.object->m_isSelected;
        case 2:

            if (!ui->createUndoObject(UndoCommand::Transform, false)) return false;
            ui->moveObject(run.object, {90.f, 60.f});
            run.movedPosition = objectPosition(run.object);
            capture("moved");
            return samePosition(run.movedPosition, run.originalPosition + CCPoint{90.f, 60.f});
        case 3:
            ui->undoLastAction(nullptr);
            capture("undo");
            return samePosition(objectPosition(run.object), run.originalPosition);
        case 4:
            ui->redoLastAction(nullptr);
            capture("redo");
            return samePosition(objectPosition(run.object), run.movedPosition);
        case 5:
            ui->undoLastAction(nullptr);
            if (!samePosition(objectPosition(run.object), run.originalPosition)) return false;
            ui->deselectObject(run.object);
            editor.m_currentLayer = 0;
            capture("layer-0");
            return !run.object->m_isSelected;
        case 6:
            editor.m_currentLayer = -1;
            editor.m_previewMode = !run.originalPreview;
            capture("preview");
            return true;
        case 7:
            editor.m_previewMode = run.originalPreview;
            editor.m_currentLayer = run.originalLayer;
            log::info("Editor mutation: object={} selected=true moved=true undo=true redo=true "
                      "restored=true layer=true preview=true", run.object->m_objectID);
            return true;
    }
    return false;
}

void auditLevel(const LevelEditorLayer& editor) {
    uint64_t transforms = 0xcbf29ce484222325ull, groups = transforms, hsv = transforms;
    const auto append = [](uint64_t& hash, uint64_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
    for (const auto* object : CCArrayExt<GameObject*>(editor.m_objects)) {
        append(transforms, object->m_objectID);
        append(transforms, std::bit_cast<uint64_t>(object->m_positionX));
        append(transforms, std::bit_cast<uint64_t>(object->m_positionY));
        append(transforms, std::bit_cast<uint32_t>(object->m_fRotationX));
        append(transforms, std::bit_cast<uint32_t>(object->m_fRotationY));
        append(transforms, std::bit_cast<uint32_t>(object->m_scaleX));
        append(transforms, std::bit_cast<uint32_t>(object->m_scaleY));
        append(transforms, object->m_editorLayer);
        append(transforms, object->m_editorLayer2);
        append(transforms, static_cast<int>(object->m_zLayer));
        append(transforms, object->m_zOrder);
        const auto groupIds = [&](const auto* storage, short count) {
            append(groups, storage != nullptr);
            append(groups, count);
            if (!storage) return;
            const auto* ids = reinterpret_cast<const short*>(storage);
            for (int i = 0; i < count; ++i) append(groups, ids[i]);
        };
        groupIds(object->m_groups, object->m_groupCount);
        groupIds(object->m_colorGroups, object->m_colorGroupCount);
        groupIds(object->m_opacityGroups, object->m_opacityGroupCount);
        for (const auto* color : {object->m_baseColor, object->m_detailColor}) {
            append(hsv, color != nullptr);
            if (!color) continue;
            append(hsv, color->m_usesHSV);
            append(hsv, std::bit_cast<uint32_t>(color->m_hsv.h));
            append(hsv, std::bit_cast<uint32_t>(color->m_hsv.s));
            append(hsv, std::bit_cast<uint32_t>(color->m_hsv.v));
            append(hsv, color->m_hsv.absoluteSaturation);
            append(hsv, color->m_hsv.absoluteBrightness);
        }
    }
    log::info("Editor properties: objects={} transforms={:016x} groups={:016x} hsv={:016x}",
              editor.m_objects->count(), transforms, groups, hsv);
}

CCPoint densePosition(const LevelEditorLayer& editor) {

    constexpr float width = 1800.f, height = 900.f;
    std::map<std::pair<int, int>, unsigned> cells;
    for (const auto* object : CCArrayExt<GameObject*>(editor.m_objects)) {
        const auto x = object->m_positionX / width, y = object->m_positionY / height;
        if (!(x > -1e8 && x < 1e8 && y > -1e8 && y < 1e8)) continue;
        ++cells[{static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y))}];
    }
    if (cells.empty()) return {0, 0};
    const auto& [cell, count] = *std::ranges::max_element(cells, {}, [](const auto& entry) { return entry.second; });
    const CCPoint focus{(cell.first + 0.5f) * width, (cell.second + 0.5f) * height};
    log::info("Editor pan path: x={} y={} cellObjects={}", focus.x, focus.y, count);
    return focus;
}

bool auditUI(LevelEditorLayer& editor) {
    auto* ui = editor.m_editorUI;
    if (!ui || !ui->m_tabsArray || !ui->m_createButtonBars || !ui->m_buildModeBtn ||
        !editor.m_objects->count()) {
        log::error("Editor UI missing build controls or objects");
        return false;
    }
    const auto tabs = ui->m_tabsArray->count();
    if (tabs < 2 || !ui->m_createButtonBars->count()) return false;
    ui->toggleMode(ui->m_buildModeBtn);
    const auto originalTab = ui->m_selectedTab;
    unsigned switched = 0;
    for (auto* tab : CCArrayExt<CCNode*>(ui->m_tabsArray)) {
        ui->onSelectBuildTab(tab);
        if (ui->m_selectedTab == tab->getTag()) ++switched;
    }
    for (auto* tab : CCArrayExt<CCNode*>(ui->m_tabsArray)) {
        if (tab->getTag() == originalTab) {
            ui->onSelectBuildTab(tab);
            break;
        }
    }
    auto* object = static_cast<GameObject*>(editor.m_objects->firstObject());
    ui->selectObject(object, true);
    const bool selected = object->m_isSelected;
    ui->deselectObject(object);
    const bool deselected = !object->m_isSelected;
    unsigned buttons = 0;
    for (const auto* bar : CCArrayExt<EditButtonBar*>(ui->m_createButtonBars)) {
        if (bar->m_buttonArray) buttons += bar->m_buttonArray->count();
    }
    log::info("Editor UI: tabs={} bars={} buttons={} switched={} selected={} deselected={}",
              tabs, ui->m_createButtonBars->count(), buttons, switched, selected, deselected);
    return buttons && switched == tabs && selected && deselected;
}

void finish(bool passed) {
    run.editor = nullptr;
    log::info("Editor benchmark: {}", passed ? "completed" : "failed");
    Loader::get()->queueInMainThread([] { utils::game::exit(false); });
}

void prepareFrame() {
    const auto zoom = zooms[run.zoom];
    auto* world = run.editor->m_objectLayer;
    if (!run.frame) run.editor->m_editorUI->updateZoom(zoom);
    const auto center = CCDirector::get()->getWinSize() * 0.5f;
    const float fraction = static_cast<float>(std::max(run.frame - warmup, 0)) / (frames - 1);
    const float x = run.focus.x + (fraction - 0.5f) * 900.f;
    world->setPosition({center.width - zoom * x, center.height - zoom * run.focus.y});
}

void reportPan() {
    auto intervals = run.intervals;
    std::ranges::sort(intervals);
    const auto ms = std::accumulate(intervals.begin(), intervals.end(), 0.0) / frames;
    constexpr size_t p95Index = (frames * 95 + 99) / 100 - 1;
    log::info("Editor pan: zoom={:.1f} frames={} fps={:.3f} frameMs={:.3f} p95Ms={:.3f} "
              "visibilityMs={:.3f} drawMs={:.3f} gridMs={:.3f} batchMs={:.3f} "
              "batchDrawMs={:.3f} atlasDrawMs={:.3f} activeObjects={}",
              zooms[run.zoom], frames, 1000. / ms, ms, intervals[p95Index], run.parts.visibility / frames,
              run.parts.editorDraw / frames, run.parts.grid / frames, run.parts.batch / frames,
              run.parts.batchDraw / frames, run.parts.atlasDraw / frames, run.parts.activeObjects / frames);
}

bool verifyPreparedSave(const std::string& prepared, size_t size, std::string_view digest) {
    DS_Dictionary dictionary;
    if (!dictionary.loadRootSubDictFromString(prepared)) return false;
    const auto packed = dictionary.getStringForKey("k4");
    if (packed.empty()) return false;
    const auto decoded = ZipUtils::decompressString(packed, false, 11);
    const bool equal = decoded.size() == size && sha256(decoded) == digest;
    log::info("Editor save round trip: levelPayloadBytes={} nativeDecodeMatches={}", packed.size(), equal);
    return equal;
}

void openEditor() {
    const auto title = Mod::get()->getLaunchArgument("editor-level");
    if (auto* levels = LocalLevelManager::get()->m_localLevels) {
        for (auto* level : CCArrayExt<GJGameLevel*>(levels)) {
            if (level->m_levelName != *title) continue;
            if (pixelsRequested()) {
                std::srand(53146);
                GameToolbox::fast_srand(53146);
            }
            auto* scene = LevelEditorLayer::scene(level, false);
            auto* editor = LevelEditorLayer::get();
            if (!scene || !editor || !editor->m_editorUI) break;
            run = {.editor = editor, .focus = densePosition(*editor)};
            auditLevel(*editor);
            auto start = Clock::now();
            auto serialized = editor->getLevelString();
            const auto serializationMs = milliseconds(Clock::now() - start);
            const auto size = serialized.size();
            auto digest = sha256(serialized);
            start = Clock::now();
            auto prepared = editor->prepareSaveData(serialized);
            const auto saveDataMs = milliseconds(Clock::now() - start);
            log::info("Editor save: serializeMs={:.3f} prepareMs={:.3f} totalMs={:.3f} bytes={} packedBytes={} sha256={}",
                      serializationMs, saveDataMs, serializationMs + saveDataMs, size, prepared.size(), digest);
            if (digest.empty() || prepared.empty()) break;
            run.preparedSave = std::move(prepared);
            run.serializedDigest = std::move(digest);
            run.serializedSize = size;
            CCDirector::get()->replaceScene(scene);
            if (const auto cap = Mod::get()->getLaunchArgument("fps")) {
                unsigned fps = 0;
                const auto end = cap->data() + cap->size();
                const auto [next, error] = std::from_chars(cap->data(), end, fps);
                if (error == std::errc{} && next == end && fps && fps <= 4800) {
                    CCDirector::get()->setAnimationInterval(1. / fps);
                }
            }
            return;
        }
    }
    log::error("Editor benchmark could not open or serialize '{}'", *title);
    finish(false);
}
}

class $modify(EditorProfileMenu, MenuLayer) {
    static void onModify(auto& self) { enableProfile(self); }

    bool init() {
        if (!MenuLayer::init()) return false;
        static bool started = false;
        if (!std::exchange(started, true)) Loader::get()->queueInMainThread(openEditor);
        return true;
    }
};

class $modify(EditorProfileLayer, LevelEditorLayer) {
    static void onModify(auto& self) { enableProfile(self); }

    bool init(GJGameLevel* level, bool noUI) {
        openTimes = {};
        opening = this;
        const auto start = Clock::now();
        const bool initialized = LevelEditorLayer::init(level, noUI);
        openTimes.init = milliseconds(Clock::now() - start);
        opening = nullptr;
        const auto& t = openTimes;
        log::info("Editor open: level='{}' initMs={:.3f} decompressMs={:.3f} createMs={:.3f} "
                  "layersMs={:.3f} sectionMs={:.3f} groupMs={:.3f} specialMs={:.3f} factoryMs={:.3f} "
                  "uiMs={:.3f} buildMs={:.3f} moveMs={:.3f} detail={} enabled={} speedup={}",
                  level->m_levelName, t.init, t.decompress, t.create, t.layers, t.sections, t.groups,
                  t.special, t.factory, t.ui, t.createMenu, t.moveMenu, Mod::get()->getLaunchFlag("editor-native-detail"),
                  Mod::get()->getSettingValue<bool>("enabled"), feather::editor::enabled(this));
        return initialized;
    }

    void createObjectsFromSetup(std::string& setup) {
        Timer timer(opening == this ? &openTimes.create : nullptr);
        LevelEditorLayer::createObjectsFromSetup(setup);
    }

    void updateVisibility(float dt) {
        auto* parts = run.editor == this ? frameParts : nullptr;
        Timer timer(parts ? &parts->visibility : nullptr);
        LevelEditorLayer::updateVisibility(dt);
        if (parts) parts->activeObjects += static_cast<unsigned>(std::max(m_activeObjectsCount, 0));
    }

    void draw() {
        Timer timer(frameParts && run.editor == this ? &frameParts->editorDraw : nullptr);
        LevelEditorLayer::draw();
    }
};

class $modify(EditorProfileSpecial, LevelEditorLayer) {
    static void onModify(auto& self) { enableProfile(self, requested() && Mod::get()->getLaunchFlag("editor-native-detail")); }

    void addSpecial(GameObject* object) {
        Timer timer(opening == this ? &openTimes.special : nullptr);
        LevelEditorLayer::addSpecial(object);
    }
};

class $modify(EditorProfileSetup, GJBaseGameLayer) {
    static void onModify(auto& self) { enableProfile(self); }

    void setupLayers() {
        Timer timer(static_cast<GJBaseGameLayer*>(opening) == this ? &openTimes.layers : nullptr);
        GJBaseGameLayer::setupLayers();
    }
};

class $modify(EditorProfileInsert, GJBaseGameLayer) {
    static void onModify(auto& self) { enableProfile(self, requested() && Mod::get()->getLaunchFlag("editor-native-detail")); }

    void addToSection(GameObject* object) {
        Timer timer(static_cast<GJBaseGameLayer*>(opening) == this ? &openTimes.sections : nullptr);
        GJBaseGameLayer::addToSection(object);
    }

    void addToGroups(GameObject* object, bool duplicate) {
        Timer timer(static_cast<GJBaseGameLayer*>(opening) == this ? &openTimes.groups : nullptr);
        GJBaseGameLayer::addToGroups(object, duplicate);
    }
};

class $modify(EditorProfileFactory, GameObject) {
    static void onModify(auto& self) { enableProfile(self, requested() && Mod::get()->getLaunchFlag("editor-native-detail")); }

    static GameObject* objectFromVector(std::vector<std::string>& values, std::vector<void*>& exists,
                                        GJBaseGameLayer* layer, bool lowDetail) {
        Timer timer(static_cast<GJBaseGameLayer*>(opening) == layer ? &openTimes.factory : nullptr);
        return GameObject::objectFromVector(values, exists, layer, lowDetail);
    }
};

class $modify(EditorProfileUI, EditorUI) {
    static void onModify(auto& self) { enableProfile(self); }

    bool init(LevelEditorLayer* editor) {
        Timer timer(opening == editor ? &openTimes.ui : nullptr);
        return EditorUI::init(editor);
    }

    void setupCreateMenu() {
        Timer timer(opening ? &openTimes.createMenu : nullptr);
        EditorUI::setupCreateMenu();
    }

    void createMoveMenu() {
        Timer timer(opening ? &openTimes.moveMenu : nullptr);
        EditorUI::createMoveMenu();
    }
};

class $modify(EditorProfileZip, ZipUtils) {
    static void onModify(auto& self) { enableProfile(self); }

    static std::string decompressString(const std::string& data, bool encrypt, int key) {
        return profileDecompression([&] { return ZipUtils::decompressString(data, encrypt, key); });
    }

    static std::string decompressString2(unsigned char* data, bool encrypt, int size, int key) {
        return profileDecompression([&] { return ZipUtils::decompressString2(data, encrypt, size, key); });
    }
};

class $modify(EditorProfileGrid, DrawGridLayer) {
    static void onModify(auto& self) { enableProfile(self); }

    void draw() {
        Timer timer(frameParts && m_editorLayer == run.editor ? &frameParts->grid : nullptr);
        DrawGridLayer::draw();
    }
};

class $modify(EditorProfileBatch, CCSpriteBatchNode) {
    static void onModify(auto& self) { enableProfile(self); }

    void visit() {
        Timer timer(frameParts ? &frameParts->batch : nullptr);
        CCSpriteBatchNode::visit();
    }
};

class $modify(EditorProfileBatchDraw, CCSpriteBatchNode) {
    static void onModify(auto& self) { enableProfile(self, requested() && Mod::get()->getLaunchFlag("editor-native-detail")); }

    void draw() {
        Timer timer(frameParts ? &frameParts->batchDraw : nullptr);
        CCSpriteBatchNode::draw();
    }
};

class $modify(EditorProfileAtlasDraw, CCTextureAtlas) {
    static void onModify(auto& self) { enableProfile(self, requested() && Mod::get()->getLaunchFlag("editor-native-detail")); }

    void drawQuads() {
        Timer timer(frameParts ? &frameParts->atlasDraw : nullptr);
        CCTextureAtlas::drawQuads();
    }
};

class $modify(EditorProfileView, CCEGLView) {
    static void onModify(auto& self) { enableProfile(self, pixelsRequested()); }

    void swapBuffers() {
        if (!run.capture.empty()) {
            run.captureFailed |= !captureEditorFrame(std::exchange(run.capture, {}));
        }
        CCEGLView::swapBuffers();
    }
};

class $modify(EditorProfileDirector, CCDirector) {
    static void onModify(auto& self) { enableProfile(self); }

    void drawEditorFrame() {
        if (run.capture.empty()) return CCDirector::drawScene();
        const auto name = std::exchange(run.capture, {});

        const bool wasPaused = std::exchange(m_bPaused, true);
        feather::editor::useNativeViewportForComparison(true);
        run.editor->updateVisibility(0.f);
        CCDirector::drawScene();
        constexpr std::array passes{"native", "candidate", "native-after"};
        for (size_t pass = 0; pass < passes.size(); ++pass) {
            feather::editor::useNativeViewportForComparison(pass != 1);
            std::srand(53146);
            GameToolbox::fast_srand(53146);
            setNextDeltaTimeZero(true);
            run.editor->updateVisibility(0.f);
            run.capture = fmt::format("{}-{}", passes[pass], name);
            CCDirector::drawScene();
            if (run.captureFailed || !run.capture.empty()) break;
        }
        feather::editor::useNativeViewportForComparison(false);
        m_bPaused = wasPaused;
    }

    void drawScene() {
        if (run.editor && pixelsRequested()) setNextDeltaTimeZero(true);
        if (!run.editor || !getRunningScene() || run.editor->getParent() != getRunningScene()) {
            return CCDirector::drawScene();
        }
        if (run.captureFailed || !run.capture.empty()) return finish(false);
        if (run.zoom == zooms.size()) {
            if (run.mutation <= 7) {
                const bool passed = exerciseMutation();
                ++run.mutation;
                if (!passed) {
                    log::error("Editor mutation failed at step {} (position {} / {})", run.mutation,
                               run.object ? objectPosition(run.object).x : 0.f,
                               run.object ? objectPosition(run.object).y : 0.f);
                    return finish(false);
                }
                return drawEditorFrame();
            }
            if (!run.playing) {
                if (!verifyPreparedSave(run.preparedSave, run.serializedSize, run.serializedDigest)) {
                    log::error("Editor save data did not round-trip through the native decoder");
                    return finish(false);
                }
                std::string().swap(run.preparedSave);
                if (!auditUI(*run.editor)) return finish(false);
                const auto start = Clock::now();
                run.editor->m_editorUI->onPlaytest(nullptr);
                run.startPlaytest = milliseconds(Clock::now() - start);
                run.playing = run.editor->m_playbackMode == PlaybackMode::Playing;
                if (!run.playing) return finish(false);
                return CCDirector::drawScene();
            }
            const auto start = Clock::now();
            run.editor->m_editorUI->onStopPlaytest(nullptr);
            const auto stop = milliseconds(Clock::now() - start);
            const bool stopped = run.editor->m_playbackMode == PlaybackMode::Not;
            log::info("Editor playtest: startMs={:.3f} stopMs={:.3f} started=true stopped={}",
                      run.startPlaytest, stop, stopped);
            return finish(stopped);
        }
        const auto now = Clock::now();
        if (run.frame > warmup) run.intervals[run.frame - warmup - 1] = milliseconds(now - run.previous);
        if (run.frame == warmup + frames) {
            reportPan();
            ++run.zoom;
            run.frame = 0;
            run.parts = {};
            return CCDirector::drawScene();
        }
        run.previous = now;
        prepareFrame();
        if (pixelsRequested() && run.frame == warmup + frames / 2) {
            run.capture = fmt::format("zoom-{:.1f}", zooms[run.zoom]);
        }
        if (run.frame >= warmup) frameParts = &run.parts;
        ++run.frame;
        drawEditorFrame();
        frameParts = nullptr;
    }
};
