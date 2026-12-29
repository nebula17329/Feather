#pragma once

#include "GpuInitContext.hpp"

#include <Geode/binding/EnhancedGameObject.hpp>
#include <Geode/binding/ParticleGameObject.hpp>
#include <Geode/binding/TextGameObject.hpp>
#include <numeric>
#include <filesystem>
#include <fstream>
#include <fmt/format.h>
#include <map>

namespace gdopti::gpu::setup::census {

using View = std::string_view;

constexpr auto families = std::to_array<View>({
    "Area", "Scale", "Enter", "EdgeFade", "DetailOrder", "DetailBlend", "LinkedArea", "Residual",
    "NativeMotion", "Animation", "Gameplay", "Bounds", "Anchor", "Layout", "Glow", "Audio",
    "Trigger", "Hidden", "Particle", "UI", "Custom", "Bitmap", "PortalBack", "Keyhole",
    "Collision", "NoVisual", "Atlas", "LinkVisible", "UnsupportedGroup", "GroupParent", "GroupRepresentative",
    "Protected", "Keyframe", "AdvancedFollow", "FollowY", "DynamicRotate", "Move", "Rotate", "Toggle",
    "Detail", "RandomArea", "HeldFrame", "Diagnostic", "Color", "OtherType", "InvalidGroups", "Null",
    "Hide", "Invisible", "Disabled", "Disabled2", "InvisibleBlock", "AreaMove", "AreaRotate", "AreaScale",
    "AreaTint", "AreaFade", "BasicEnter", "RandomEnter", "Synced", "AnimatedChild", "RotateAction", "SpecialAnimation",
    "TextRoot"
});
constexpr auto retention = std::to_array<View>({
    "gameplay collision", "sample Area Scale+Move affine", "sample Area Rotate+Move affine",
    "individual oblique affine", "individual moving glow position", "group representative",
    "new group combination", "font index overflow", "co-located emitter", "vertical camera lock",
    "wrap in emitter column", "toggled emitter stack", "random Area order", "diff keeps native",
    "section order", "Link Visible",
});
constexpr auto checks = std::to_array<View>({
    "Area class/capability", "Area settings", "Area target route", "Edit group", "Edit effect ID",
    "Edit linked target", "Scale class/capability", "only Move", "relative Scale", "relative rotation",
    "Scale easing", "Scale routing", "Scale factors", "Enter Custom settings", "Enter Basic mode",
    "Enter shared side", "Enter Classic override", "native Area group", "routed tint mismatch",
    "unresolved linked route", "linked transform", "stepped residual", "instant Move overlap",
    "Basic+Area Rotate", "Basic+Area Scale", "Basic+Area Move", "shader Tint", "Area edge fade",
    "Area bounds", "Area HSV child", "Area offset", "Area parent", "Area group limit", "Area group parent",
    "Area black", "Area geometry anchor", "Area variance", "Scale bounds", "unequal Scale axes",
    "pending bounds", "native Area", "native Scale", "unsupported Enter", "relative gameplay",
    "expanded gameplay", "native motion", "animated gameplay", "rotated bounds", "native transform",
    "Link Visible", "protected", "parent", "held activation", "held geometry", "held native",
    "held blend", "held children", "held audio", "Basic black", "Basic glow", "Scale+Enter child",
    "Classic Scale+Enter", "gameplay Enter Fade", "native Enter detachment"
});

constexpr auto conditions = std::to_array<View>({
    "Scale with Area rotation", "Scale with Basic child", "Scale parent", "Scale stick", "Scale offsets",
    "Scale zero/nonfinite", "Scale flip mismatch", "Scale asymmetry", "Scale skew", "Scale anchor",
    "Scale pivot rotation", "Scale reflective pivot", "Scale rotated child", "motion unsupported topology",
    "motion group limit", "motion Area", "motion parent", "motion offset", "motion audio/stick",
    "motion anchor/skew", "motion extra transform", "mismatched axes", "mismatched X", "mismatched Y",
    "mismatched offset", "edge blend", "edge Enter", "edge angles", "edge transform", "edge glow",
    "edge ignore", "mixed detail tree", "mixed fixed normal", "mixed child", "mixed anchor", "mixed skew",
    "missing Enhanced class", "no synced animation", "rotation action", "special animation", "animate on trigger",
    "animation offset", "frame range", "animated child", "running actions", "enhanced group", "attached particles",
    "held frame", "random Enter", "anchor Toggle/Move", "anchor pivot", "anchor independent blend",
    "anchor split detail", "anchor detail children", "anchor no-fade", "retained Enter", "retained Fade Scale",
    "retained Classic Scale", "custom glow", "Area tint", "unattached detail", "no Enter replay",
    "group parent", "group representative"
});

template <auto& names>
consteval uint64_t flag(View name) {
    static_assert(names.size() <= 64);
    for (size_t i = 0; i < names.size(); ++i) if (names[i] == name) return uint64_t{1} << i;
    throw "Missing census mask name";
}
consteval uint64_t family(View name) { return flag<families>(name); }
consteval uint64_t keep(View name) { return flag<retention>(name); }
consteval uint64_t condition(View name) { return flag<conditions>(name); }
consteval uint64_t gate(View name) { return flag<checks>(name); }

constexpr auto gameplayNames = std::to_array<View>({
    "animated hazard", "portal", "pad", "orb", "special", "modifier",
    "secret coin", "user coin", "collectible", "breakable"
});
static_assert(gameplayNames.size() == static_cast<size_t>(LiveGameplay::Count));

struct Row {
    int uid = -1, id = -1, type = -1;
    View category = "other", disposition, reason, fallback = "-", enter = "-", detail = "-";
    uint64_t features = 0, blockers = 0, gates = 0, extra = 0, retained = 0;
    unsigned effects = 0;

    void block(View first, uint64_t mask) {
        if (reason.empty()) reason = first;
        blockers |= mask;
    }
    void check(bool failed, uint64_t bit, uint64_t mask = 0) {
        if (failed) {
            gates |= bit;
            blockers |= mask;
        }
    }
    void test(bool failed, uint64_t bit, uint64_t mask = 0) {
        if (failed) {
            extra |= bit;
            blockers |= mask;
        }
    }
    void decoration(LiveDecoration kind) {
        constexpr auto routes = std::to_array<View>({
            "live_anchor", "live_motion", "live_animated", "live_audio", "live_effect",
            "live_layout", "live_layout", "live_layout", "live_layout"
        });
        static_assert(routes.size() == static_cast<size_t>(LiveDecoration::Count));
        disposition = routes[static_cast<size_t>(kind)];
        if (kind == LiveDecoration::AudioScale) blockers |= family("Audio");
    }
    void skip(View why, uint64_t bits) {
        block(why, bits);
        disposition = "skipped_early_exit";
        if (reason != why) fallback = why;
    }
    void replay(bool native) {
        reason = "-";
        disposition = native ? "retained_gpu" : "detached_gpu";
    }

    void describe(GameObject& obj, const InitContext& ctx, uint32_t flags, uint16_t membership,
                  bool isGameplay, bool hidden, bool isLabel) {
        using namespace group_flags;
        uid = obj.m_uniqueID;
        id = obj.m_objectID;
        type = static_cast<int>(obj.m_objectType);
        const bool decor = obj.m_objectType == GameObjectType::Decoration;
        const bool collision = obj.m_objectType == GameObjectType::CollisionObject;
        const bool portal = decor && (id == kPortalBackObjectId || id == kTeleportExitObjectId ||
                                      id == kAlternateTeleportExitObjectId);
        const bool keyhole = decor && id == kKeyholeObjectId && obj.m_colorSpriteLocked;
        const bool emitter = typeinfo_cast<ParticleGameObject*>(&obj) != nullptr;

        const bool textRoot = typeinfo_cast<TextGameObject*>(&obj) != nullptr;
        if (obj.m_isTrigger) category = "trigger";
        else if (emitter) category = "particle";
        else if (collision) category = "collision_only";
        else if (isLabel || textRoot) category = "bitmap_text";
        else if (portal || keyhole) category = "portal_back/keyhole";
        else if (obj.m_isUIObject) category = "ui_container";
        else if (obj.m_addToNodeContainer) category = "custom_container";
        else if (hidden) category = "hidden_flag";
        else if (decor) category = "decoration";
        else if (isGameplay) category = "gameplay";

        const auto feature = [&](bool on, uint64_t mask) { if (on) features |= mask; };
        feature(obj.m_isTrigger, family("Trigger"));
        feature(emitter || obj.m_hasParticles || obj.m_particle, family("Particle"));
        feature(collision, family("Collision"));
        feature(isLabel || textRoot, family("Bitmap"));
        feature(textRoot, family("TextRoot"));
        feature(portal, family("PortalBack"));
        feature(keyhole, family("Keyhole"));
        feature(obj.m_isUIObject, family("UI"));
        feature(obj.m_addToNodeContainer, family("Custom"));
        feature(hidden, family("Hidden"));
        feature(obj.m_isHide, family("Hide"));
        feature(obj.m_isInvisible, family("Invisible"));
        feature(obj.m_isDisabled, family("Disabled"));
        feature(obj.m_isDisabled2, family("Disabled2"));
        feature(obj.m_isInvisibleBlock, family("InvisibleBlock"));
        feature(isGameplay, family("Gameplay"));
        feature(obj.m_colorSprite, family("Detail"));
        feature(obj.m_glowSprite && !obj.m_hasNoGlow, family("Glow"));
        feature(obj.m_usesAudioScale && !obj.m_hasNoAudioScale, family("Audio"));
        feature(obj.m_linkVisibleIndex > 0, family("LinkVisible"));
        feature(obj.m_hasGroupParent || obj.m_hasGroupParentsString, family("GroupParent"));
        feature(ctx.cls.protectedObjs.contains(&obj), family("Protected"));
        feature(ctx.cls.groupRepresentatives.contains(&obj), family("GroupRepresentative"));
        feature(obj.m_useObjectRect || obj.m_shouldUseOuterOb || obj.m_orientedBox ||
                obj.m_customBoxOffset.x != 0 || obj.m_customBoxOffset.y != 0, family("Bounds"));
        feature(obj.m_classType == GameObjectClassType::Animated ||
                obj.m_classType == GameObjectClassType::Enhanced, family("Animation"));
        feature(obj.m_hasAnimatedChild, family("AnimatedChild"));
        if (auto* enhanced = typeinfo_cast<EnhancedGameObject*>(&obj)) {
            feature(enhanced->m_usesSpecialAnimation, family("SpecialAnimation"));
            feature(enhanced->getHasSyncedAnimation(), family("Synced"));
            feature(enhanced->getHasRotateAction(), family("RotateAction"));
        }

        const auto& graph = ctx.graph;
        auto areaFlags = flags;
        const auto routes = graph.linkedAreaTargets.find(&obj);
        if (routes != graph.linkedAreaTargets.end()) {
            for (const auto& list : routes->second) areaFlags |= list.modes << kAreaModeShift;
        }
        const auto area = resolveAreaModes(areaFlags);
        const bool linked = area.linkedAreaGroup || routes != graph.linkedAreaTargets.end() ||
                            graph.nativeLinkedAreaTargets.contains(&obj);
        feature(linked, family("LinkedArea"));
        feature(linked || area.usesArea || area.nativeAreaGroup, family("Area"));
        feature(area.move, family("AreaMove"));
        feature(area.rotate, family("AreaRotate"));
        feature(area.scale, family("AreaScale"));
        feature(area.fade, family("AreaFade"));
        feature(area.tint, family("AreaTint"));
        feature((flags & (Scale | NativeScale)) != 0, family("Scale"));
        feature((flags & NativeMotion) != 0, family("NativeMotion"));
        feature((flags & Unsupported) != 0, family("UnsupportedGroup"));
        feature((flags & AdvancedFollow) != 0, family("AdvancedFollow"));
        feature((flags & FollowY) != 0, family("FollowY"));
        feature((flags & Keyframe) != 0, family("Keyframe"));
        feature((flags & DynamicRotate) != 0, family("DynamicRotate"));
        feature((flags & Rotate) != 0, family("Rotate"));
        feature((membership & Moves) != 0, family("Move"));
        feature((membership & Toggles) != 0, family("Toggle"));
        const bool affected = !obj.m_ignoreEnter && !obj.m_isDontEnter &&
                              graph.affectedEnterChannels.contains(obj.m_enterChannel);
        feature(affected, family("Enter"));
        const size_t channel = obj.m_enterChannel;
        if (affected && channel < kEnterChannelCount) {
            feature(graph.basicEnterChannels[channel], family("BasicEnter"));
            feature(graph.randomEnterChannels[channel], family("RandomEnter"));
            gates |= uint64_t(graph.nativeEnterReasons[channel]) * gate("Enter Custom settings");
        }

        if (obj.m_groups && obj.m_groupCount > 0) {
            for (const auto group : std::span(*obj.m_groups).first(
                     std::min<size_t>(obj.m_groupCount, obj.m_groups->size()))) {
                const auto a = graph.areaTriggerGates.find(group);
                if (a != graph.areaTriggerGates.end()) gates |= uint64_t(a->second) * gate("Area class/capability");
                const auto s = graph.scaleTriggerGates.find(group);
                if (s != graph.scaleTriggerGates.end()) gates |= uint64_t(s->second) * gate("Scale class/capability");
            }
        }

        blockers = features & (family("Trigger") | family("Hidden") | family("UI") | family("Custom") |
            family("Collision") | family("PortalBack") | family("Keyhole") |
            family("Particle") | family("UnsupportedGroup") | family("LinkVisible"));
        if (isLabel) blockers |= family("Bitmap");
        if (flags & NativeArea) blockers |= family("Area");
        if (flags & NativeScale) blockers |= family("Scale");
        if (graph.nativeLinkedAreaTargets.contains(&obj)) blockers |= family("Area") | family("LinkedArea");
        if (affected && graph.nativeEnterChannels.contains(obj.m_enterChannel)) blockers |= family("Enter");
        if (features & family("Protected")) blockers |= family("Protected") | family("Anchor");
    }
};

struct Census {
    std::vector<Row> rows;
    std::vector<size_t> deferred;
    Row* current = nullptr;

    explicit Census(size_t count) : rows(count) {}
    Row& row() { return *current; }
    void begin(size_t i) {
        current = &rows[i < rows.size() ? i : deferred.at(i - rows.size())];
    }

    void write(const InitContext& ctx, bool betterVisuals, bool diffNative) const {

        namespace fs = std::filesystem;
        std::array<wchar_t, MAX_PATH> path{};
        const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!size || size >= path.size()) return;
        const fs::path exe(path.data());
        if (exe.filename() != L"GeometryDash-GD-Opti.exe" || exe.parent_path().filename() != L"GD Test") return;
        const auto dir = exe.parent_path() / "graphics" / "build" / "census";
        std::error_code error;
        if (!fs::is_directory(dir.parent_path(), error)) return;
        fs::create_directory(dir, error);
        if (error) {
            log::error("Cannot create object census directory: {}", error.message());
            return;
        }
        const auto file = dir / fmt::format("setup-{}.tsv", GetCurrentProcessId());
        std::map<View, size_t> totals;
        std::array<size_t, 4> effects{};
        size_t collision = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto& r = rows[i];
            if (r.disposition.empty() || r.reason.empty() ||
                (r.disposition == "retained_gpu") != (r.retained != 0)) {
                log::error("Incomplete object census at index {} (id={})", i, r.id);
                return;
            }
            ++totals[r.disposition];
            collision += (r.retained & keep("gameplay collision")) != 0;
            for (size_t bit = 0; bit < effects.size(); ++bit) effects[bit] += (r.effects >> bit) & 1u;
        }

        const auto& stats = ctx.stats;
        const auto live = [&](LiveDecoration d) { return stats.liveDecorationCounts[static_cast<size_t>(d)]; };
        const auto sum = [](const auto& a) { return std::accumulate(a.begin(), a.end(), size_t{}); };
        const auto promoted = ctx.cls.promoted->objects.size();
        if (totals["detached_gpu"] != (diffNative ? 0 : promoted) ||
            totals["retained_gpu"] != ctx.cls.nativeObjectsWithReplayedVisuals.size() + (diffNative ? promoted : 0) ||
            collision != stats.replayedGameplay ||
            totals["live_layout"] != live(LiveDecoration::Layout) + live(LiveDecoration::AtlasRoute) +
                live(LiveDecoration::BitmapText) + live(LiveDecoration::Other) ||
            totals["live_effect"] != live(LiveDecoration::Effect) ||
            totals["live_anchor"] != live(LiveDecoration::Anchor) ||
            totals["live_motion"] != live(LiveDecoration::MotionTarget) ||
            totals["live_animated"] != live(LiveDecoration::Animation) ||
            totals["live_audio"] != live(LiveDecoration::AudioScale) ||
            totals["live_container"] != sum(stats.liveContainerCounts) ||
            totals["live_gameplay"] != sum(stats.liveGameplayCounts) + stats.promotedSolids +
                stats.promotedSlopes + stats.promotedHazards ||
            effects != std::array{stats.liveAreaEffects, stats.liveScaleEffects, stats.liveEnterEffects, stats.liveEdgeFades}) {
            log::error("Object census disagrees with native classification counters");
            return;
        }
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << "# census-v1\t" << (betterVisuals ? "bv" : "default") << '\t' << rows.size() << '\n';
        const auto legend = [&](View field, const auto& names) {
            out << "# " << field;
            for (View name : names) out << '\t' << name;
            out << '\n';
        };
        legend("families", families);
        legend("checks", checks);
        legend("conditions", conditions);
        legend("effects", std::to_array<View>({"Area", "Scale", "Enter", "EdgeFade"}));
        legend("retention", retention);
        for (const auto& [key, n] : totals) out << "# count\t" << key << '\t' << n << '\n';
        out << "index\tuid\tid\ttype\tcategory\tdisposition\tfirst\tfallback\tfeatures\tblockers\tchecks"
               "\teffects\tenter\tdetail\tretention\tconditions\n";
        fmt::memory_buffer buffer;
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto& r = rows[i];
            fmt::format_to(std::back_inserter(buffer),
                "{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:x}\t{:x}\t{:x}\t{:x}\t{}\t{}\t{:x}\t{:x}\n",
                i, r.uid, r.id, r.type, r.category, r.disposition, r.reason, r.fallback,
                r.features, r.blockers, r.gates, r.effects, r.enter, r.detail, r.retained, r.extra);
            if (buffer.size() >= 65536) {
                out.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                buffer.clear();
            }
        }
        out.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        out.close();
        if (!out) log::error("Could not write object census");
        else log::info("GPU object census: {} rows, detached={}, retained={}, skipped={}", rows.size(),
                       totals["detached_gpu"], totals["retained_gpu"], totals["skipped_early_exit"]);
    }
};

}
