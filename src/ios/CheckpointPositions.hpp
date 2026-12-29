#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace gdopti::ios {

template<class Checkpoint, class Object>
class CheckpointPositions {
    struct Position { Object* object; double x, y; };
    struct Snapshot {
        Checkpoint* key;
        unsigned id;
        std::vector<Position> positions;
    };
    static constexpr size_t maxPositions = (6u << 20) / sizeof(Position);
    std::deque<Snapshot> entries;

    auto find(Checkpoint* cp) {
        return std::find_if(entries.begin(), entries.end(), [cp](const Snapshot& s) {
            return s.key == cp && s.id == cp->m_uID;
        });
    }

public:
    void forget(Checkpoint* cp) {
        std::erase_if(entries, [cp](const Snapshot& s) { return s.key == cp; });
    }
    void clear() { entries.clear(); }

    void capture(Checkpoint* cp, bool created, const auto& dynamic, const auto& members,
                 const auto& combos, const auto& anchors) {
        if (!cp || (!created && find(cp) != entries.end())) return;
        forget(cp);
        if (members.empty() || dynamic.empty()) return;

        const size_t count = std::count_if(dynamic.begin(), dynamic.end(),
            [&](auto* obj) { return members.contains(obj); });
        if (!count || count > maxPositions) return;
        size_t total = count;
        for (const auto& s : entries) total += s.positions.capacity();
        while (!entries.empty() && (entries.size() >= 16 || total > maxPositions)) {
            total -= entries.front().positions.capacity();
            entries.pop_front();
        }
        Snapshot snapshot{cp, cp->m_uID, {}};
        snapshot.positions.reserve(count);
        for (auto* obj : dynamic) {
            auto it = members.find(obj);
            if (it == members.end()) continue;
            const auto& member = *it->second;
            double dx = 0, dy = 0;
            for (auto index : combos[member.combo].anchors) {
                const auto& a = anchors[index];

                dx += a.object->m_positionX - a.x;
                dy += a.object->m_positionY - a.y;
            }
            const double x = member.x + dx, y = member.y + dy;
            if (std::isfinite(x) && std::isfinite(y)) snapshot.positions.push_back({obj, x, y});
        }
        if (!snapshot.positions.empty()) entries.push_back(std::move(snapshot));
    }

    static void loadNative(Checkpoint* cp, const auto& moving, auto load) {
        if (!cp || moving.empty()) return load();
        auto& refs = cp->m_vectorSavedObjectStateRef;
        const auto detached = [&](const auto& ref) { return moving.contains(ref.m_gameObject); };
        if (std::none_of(refs.begin(), refs.end(), detached)) return load();
        using Refs = std::remove_reference_t<decltype(refs)>;
        struct Restore {
            Refs& target;
            Refs saved;
            ~Restore() { target.swap(saved); }
        };
        Restore restore{refs, {}};
        restore.saved.swap(refs);
        for (const auto& ref : restore.saved) if (!detached(ref)) refs.push_back(ref);
        load();
    }

    void populate(Checkpoint* cp) {
        if (!cp) return;
        auto it = find(cp);
        if (it == entries.end()) return;
        auto& refs = cp->m_vectorSavedObjectStateRef;
        std::unordered_map<Object*, size_t> indices;
        for (size_t i = 0; i < refs.size(); ++i) indices.emplace(refs[i].m_gameObject, i);
        for (const auto& p : it->positions) {
            auto [index, fresh] = indices.try_emplace(p.object, refs.size());
            auto& ref = fresh ? refs.emplace_back() : refs[index->second];
            ref.m_gameObject = p.object;
            ref.m_positionX = p.x;
            ref.m_positionY = p.y;
            ref.m_stepStartX = float(p.x);
            ref.m_stepStartY = float(p.y);
        }
    }
};

}
