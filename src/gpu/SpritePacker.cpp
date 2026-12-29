#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

bool GpuStaticRenderer::uploadReplayBuffers() {
    using B = ComputeBackend;
    if (!slots_ || slots_ > slotCap_ || channels_.empty() || channels_.size() > slots_) return false;
    capacity_ = std::min(slots_, visibleCap_);
    decltype(channelIndex_){}.swap(channelIndex_);
    blendStates_.resize(channels_.size());
    palette_.resize(channels_.size());
    offsets_.resize(combos_.size());
    poseIndices_.resize(std::max<size_t>(liveParts_.size(), 1));
    tracked_.resize(liveParts_.size());
    for (uint32_t i = 0; i < liveParts_.size(); ++i) {
        auto* obj = liveParts_[i].root;
        if (firstLivePart_.try_emplace(obj, i).second && obj->m_isActivated) trackLive(obj);
    }
    if (!sampleInputs()) return false;
    for (auto* b : {&sprites_, &poseMap_, &livePoses_, &effects_, &easing_, &variance_, &blends_, &colors_, &groups_, &scratch_, &scratchIds_, &counter_, &ids_,
                    &buffers_.vertices, &buffers_.commands, &buffers_.stitchedCommands})
        *b = B::createBuffer();
    auto indices = B::createQuadIndices(std::min(capacity_ + 1024, indexPageCap_));
    if (!indices) return false;
    B::setupDraw(buffers_, indices);
    B::destroyBuffer(indices);
    if (!buffers_.layout) return false;

    B::storeCopy(sprites_, slots_ * sizeof(GpuSprite), nullptr, BufferUsage::Static);
    const auto saved = B::uploadBinding();
    B::bindUpload(sprites_);
    std::vector<GpuSprite> page;
    page.reserve(1024);
    uint32_t next = 0;
    auto flush = [&] {
        B::uploadSubData((next - page.size()) * sizeof(GpuSprite), page.size() * sizeof(GpuSprite), page.data());
        page.clear();
    };
    bool valid = true;
    for (auto& [batch, plan] : batches_) {
        const auto blend = batch->getBlendFunc();
        plan.src = blend.src;
        plan.dst = blend.dst;
        plan.texture = batch->getTexture();
        plan.begin = next;
        std::stable_sort(plan.parts.begin(), plan.parts.end(), [](const Part& a, const Part& b) {

            return a.order < b.order;
        });
        plan.keys.reserve(plan.parts.size());
        for (auto& part : plan.parts) {
            plan.keys.push_back(part.order);
            valid &= emitSprite(part, page.emplace_back());
            if (++next % 1024 == 0) flush();
        }
        std::vector<Part>().swap(plan.parts);
    }
    if (!page.empty()) flush();
    B::bindUpload(saved);
    std::vector<GpuSprite>().swap(page);
    if (!valid || next != slots_ || !mobile::healthy()) return false;
    for (auto b : {scratch_, buffers_.vertices}) B::storeCopy(b, capacity_ * 4 * sizeof(GpuVertex), nullptr);
    for (auto b : {scratchIds_, ids_}) B::storeCopy(b, capacity_ * sizeof(uint32_t), nullptr);
    B::storeCopy(buffers_.commands, ((slots_ + 127) / 128) * sizeof(DrawElementsIndirectCommand), nullptr);
    B::storeCopy(buffers_.stitchedCommands, sizeof(DrawElementsIndirectCommand), nullptr);
    B::storeCopy(colors_, palette_.size() * sizeof(Color), nullptr);
    B::storeCopy(groups_, offsets_.size() * sizeof(MobileCombo), nullptr);
    B::storeCopy(poseMap_, poseIndices_.size() * sizeof(uint32_t), nullptr);
    B::storeCopy(livePoses_, sizeof(LivePose), nullptr);
    const auto& easing = layer_->m_enterEasingValues;
    if (easing.size() > (1u << 19)) return false;
    easingCount_ = easing.size();
    B::storeCopy(easing_, std::max<size_t>(1, easing.size()) * sizeof(float), easing.empty() ? nullptr : easing.data());
    B::storeCopy(blends_, blendStates_.size() * sizeof(uint32_t), nullptr);
    B::storeCopy(variance_, sizeof(layer_->m_varianceValues), nullptr);
    B::storeCopy(counter_, sizeof(uint32_t), nullptr);
    return mobile::healthy();
}

}
#else
#include "WorkerFp.hpp"
#include "SpritePacker.hpp"
#include "GpuInitContext.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/EnhancedGameObject.hpp>
#include <Geode/binding/GameObject.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace setup {
namespace {

size_t alignGradientTileEdges(std::span<const GradientTile> tiles, std::span<SortEntry> entries,
                              std::span<SpriteQuadInput> quads) {
    using Point = std::array<double, 2>;
    struct Edge {
        uint32_t entry;
        const CCSpriteFrame* frame;
        size_t side;
        Point first, last;
        double midpointX;
        size_t mate = SIZE_MAX;
        double error = 0.5;
    };
    std::vector<Edge> edges;
    edges.reserve(tiles.size() * 4);
    for (const auto& [index, frame] : tiles) {
        const auto& quad = quads[entries[index].quadIndex];
        const auto& xf = quad.transform;
        const double determinant = double(xf.a) * xf.d - double(xf.b) * xf.c;
        if (!std::isfinite(determinant) || determinant == 0.0) continue;
        const auto corner = [&](double x, double y) -> Point {
            return {xf.a * x + xf.c * y + xf.tx, xf.b * x + xf.d * y + xf.ty};
        };
        const std::array corners{corner(quad.left, quad.bottom), corner(quad.right, quad.bottom),
                                 corner(quad.right, quad.top), corner(quad.left, quad.top)};
        for (size_t side = 0; side < corners.size(); ++side) {
            Point first = corners[side];
            Point last = corners[(side + 1) % corners.size()];
            if (determinant < 0.0) std::swap(first, last);
            if (!std::isfinite(first[0]) || !std::isfinite(first[1]) ||
                !std::isfinite(last[0]) || !std::isfinite(last[1])) continue;
            edges.push_back({index, frame, side, first, last, (first[0] + last[0]) * 0.5});
        }
    }
    std::ranges::sort(edges, {}, &Edge::midpointX);
    const auto distanceSquared = [](const Point& a, const Point& b) {
        const double x = a[0] - b[0];
        const double y = a[1] - b[1];
        return x * x + y * y;
    };
    for (size_t i = 0; i < edges.size(); ++i) {
        auto& a = edges[i];
        const auto& sprite = entries[a.entry];
        for (size_t j = i + 1; j < edges.size(); ++j) {
            auto& b = edges[j];
            if (b.midpointX - a.midpointX > 0.5) break;
            const auto& other = entries[b.entry];
            if (sprite.drawOrder == other.drawOrder || a.frame != b.frame ||
                sprite.targetBatch != other.targetBatch ||
                sprite.sprite.comboIndex != other.sprite.comboIndex) continue;
            const double error = distanceSquared(a.first, b.last) + distanceSquared(a.last, b.first);
            if (error < a.error) { a.error = error; a.mate = j; }
            if (error < b.error) { b.error = error; b.mate = i; }
        }
    }
    size_t aligned = 0;
    for (size_t i = 0; i < edges.size(); ++i) {
        const auto& a = edges[i];
        if (a.mate == SIZE_MAX || a.mate <= i || edges[a.mate].mate != i) continue;
        const auto& b = edges[a.mate];
        const auto shift = [&](const Edge& edge, const Edge& other) {
            const double nx = edge.last[1] - edge.first[1];
            const double ny = edge.first[0] - edge.last[0];
            const double dx = ((other.first[0] - edge.last[0]) + (other.last[0] - edge.first[0])) * 0.5;
            const double dy = ((other.first[1] - edge.last[1]) + (other.last[1] - edge.first[1])) * 0.5;
            const auto& xf = quads[entries[edge.entry].quadIndex].transform;
            const double localAxis = edge.side % 2 == 0 ? nx * xf.c + ny * xf.d : nx * xf.a + ny * xf.b;
            return static_cast<float>((nx * dx + ny * dy) / localAxis);
        };
        const float shiftA = shift(a, b);
        const float shiftB = shift(b, a);

        if (!(std::abs(shiftA) <= 0.125f && std::abs(shiftB) <= 0.125f)) continue;
        for (const auto& [edge, delta] : {std::pair{&a, shiftA}, std::pair{&b, shiftB}}) {
            auto& entry = entries[edge->entry];
            auto& quad = quads[entry.quadIndex];
            const std::array bounds{&quad.bottom, &quad.right, &quad.top, &quad.left};
            *bounds[edge->side] += delta;
            if (entry.sprite.flags & kSpriteAffineReplay) {
                auto& local = entry.sprite.localP;
                local[0] = quad.left; local[1] = quad.bottom;
                local[2] = quad.right; local[3] = quad.bottom;
                local[4] = quad.top;
            }
        }
        ++aligned;
    }
    return aligned;
}

bool buildSpriteQuad(GpuSprite& sprite, const SortEntry& entry, const SpriteQuadInput& input) {
    const auto& xf = input.transform;
    const bool grouped = sprite.comboIndex != 0;
    const bool affine = (sprite.flags & kSpriteAffineReplay) != 0;
    const auto xform = [&](float localX, float localY) {
        const float x = xf.a * localX + xf.c * localY + xf.tx;
        const float y = xf.b * localX + xf.d * localY + xf.ty;
        if (!grouped) return std::array{x, y};
        const float cx = affine ? static_cast<float>(sprite.liveCenter[0]) : sprite.startCenter[0];
        const float cy = affine ? static_cast<float>(sprite.liveCenter[1]) : sprite.startCenter[1];
        return std::array{x - cx, y - cy};
    };
    const std::array corners{xform(input.left, input.bottom), xform(input.right, input.bottom),
                             xform(input.right, input.top), xform(input.left, input.top)};
    if (!affine) {
        for (size_t i = 0; i < corners.size(); ++i) {
            sprite.localP[2 * i] = corners[i][0];
            sprite.localP[2 * i + 1] = corners[i][1];
        }
    }
    if (entry.boundsRadius) {
        for (const auto& corner : corners) {
            sprite.radius = std::max(sprite.radius, std::hypot(corner[0], corner[1]));
        }
        sprite.radius += 1.0f;
    }
    return !entry.duplicateQuad && std::fabs(corners[1][0] - corners[0][0]) < 1e-4f &&
        std::fabs(corners[2][1] - corners[0][1]) < 1e-4f;
}

auto drawKey(const auto& entry) {
    return std::tie(entry.targetBatch, entry.zOrder, entry.drawOrder, entry.subIndex);
}

std::vector<SortKey> sortForInit(std::vector<SortEntry>& entries, std::vector<SortedBatch>& ranges) {
    const auto input = std::span<const SortEntry>(entries);
    const auto workers = initWorkerCount(entries.size(), 16'384);
    if (workers > 1) {
        struct Batch {
            size_t first = 0;
            size_t count = 0;
            size_t next = 0;
        };
        // Local counts give each worker a stable slice of every batch.
        // Pointers into the maps survive insertion and the prefix sum.
        std::array<std::map<CCSpriteBatchNode*, Batch>, kMaxInitWorkers> local;
        auto entryBatches = std::make_unique_for_overwrite<Batch*[]>(input.size());
        runInitWorkers(workers, [&](size_t w) {
            CCSpriteBatchNode* previous = nullptr;
            Batch* batch = nullptr;
            for (size_t i = input.size() * w / workers; i < input.size() * (w + 1) / workers; ++i) {
                if (!batch || input[i].targetBatch != previous) {
                    previous = input[i].targetBatch;
                    batch = &local[w][previous];
                }
                ++batch->count;
                entryBatches[i] = batch;
            }
        });
        std::map<CCSpriteBatchNode*, Batch> batches;
        for (const auto& slice : local) {
            for (const auto& [target, batch] : slice) batches[target].count += batch.count;
        }
        std::vector<Batch*> jobs;
        jobs.reserve(batches.size());
        size_t first = 0;
        for (auto& [target, batch] : batches) {
            batch.first = batch.next = first;
            first += batch.count;
            jobs.push_back(&batch);
            ranges.push_back({target, static_cast<uint32_t>(batch.first), static_cast<uint32_t>(batch.count)});
        }
        std::ranges::sort(jobs, std::greater<>{}, &Batch::count);
        for (auto& slice : local) {
            for (auto& [target, batch] : slice) {
                auto& next = batches.at(target).next;
                batch.next = next;
                next += batch.count;
            }
        }
        std::vector<SortKey> keys(input.size());
        runInitWorkers(workers, [&](size_t w) {
            for (size_t i = input.size() * w / workers; i < input.size() * (w + 1) / workers; ++i) {
                const auto& entry = input[i];
                keys[entryBatches[i]->next++] = {atlasOrderKey(entry.zOrder, entry.drawOrder), entry.subIndex,
                                                 static_cast<uint32_t>(i)};
            }
        });
        const auto order = [](const SortKey& key) { return std::tie(key.order, key.subIndex); };
        const auto less = [&](const SortKey& a, const SortKey& b) { return order(a) < order(b); };
        std::atomic<size_t> nextJob = 0;
        std::atomic<bool> duplicate = false;
        runInitWorkers(std::min(workers, jobs.size()), [&](size_t) {
            for (size_t job = nextJob.fetch_add(1, std::memory_order_relaxed); job < jobs.size();
                 job = nextJob.fetch_add(1, std::memory_order_relaxed)) {
                const auto& batch = *jobs[job];
                auto range = std::span(keys).subspan(batch.first, batch.count);
                if (!std::ranges::is_sorted(range, less)) std::ranges::sort(range, less);
                if (std::ranges::adjacent_find(range, [&](const auto& a, const auto& b) {
                    return order(a) == order(b);
                }) != range.end()) duplicate.store(true, std::memory_order_relaxed);
            }
        });
        // Mod-added objects can have duplicate arrival IDs. Keep the original
        // full-entry sort for levels with equivalent keys.
        if (!duplicate.load(std::memory_order_relaxed)) return keys;
        ranges.clear();
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return drawKey(a) < drawKey(b); });
    for (uint32_t i = 0; i < entries.size();) {
        auto* batch = entries[i].targetBatch;
        uint32_t j = i + 1;
        while (j < entries.size() && entries[j].targetBatch == batch) ++j;
        ranges.push_back({batch, i, j - i});
        i = j;
    }
    return {};
}

} // namespace

void detachPromotedSections(PlayLayer* layer, const PromotedObjects& promoted) {
    // Ordinary decorations have one non-owning section entry. Keep GD's

    size_t removed = 0;
    for (auto* obj : promoted.nativeSectionRemovals) {
        removed += obj->m_outerSectionIndex >= 0;
        detachPromotedDecoration(layer, obj);
    }
    for (size_t x = 0; x < layer->m_sections.size(); ++x) {
        auto* column = layer->m_sections[x];
        if (!column) continue;
        auto& sizes = *layer->m_sectionSizes[x];
        for (size_t y = 0; y < column->size(); ++y) {
            auto* section = (*column)[y];
            if (!section) continue;
            int write = 0;
            for (int read = 0; read < sizes[y]; ++read) {
                auto* obj = (*section)[read];
                if (obj && obj->m_outerSectionIndex == static_cast<int>(x) &&
                    obj->m_middleSectionIndex == static_cast<int>(y) && promoted.contains(obj)) {
                    obj->m_outerSectionIndex = -1;
                    ++removed;
                    continue;
                }
                if (write != read) {
                    (*section)[write] = obj;
                    if (obj) obj->m_someOtherIndex = write;
                }
                ++write;
            }
            sizes[y] = write;
        }
    }
    if (removed != promoted.sectionCount) {
        for (auto* obj : promoted.objects) {
            if (obj->m_outerSectionIndex >= 0) detachPromotedDecoration(layer, obj);
        }
    }
}

void detachPotatoSprites(GameObject& object) {
    for (auto* sprite : {static_cast<CCSprite*>(&object), object.m_colorSprite, object.m_glowSprite}) {
        if (!sprite || !sprite->getParent()) continue;
        bool ownedByObject = false;
        for (auto* parent = sprite->getParent(); parent; parent = parent->getParent()) {
            if (parent == &object) { ownedByObject = true; break; }
        }
        if (!ownedByObject) sprite->removeFromParentAndCleanup(true);
    }
}

}

using namespace setup;

void GpuStaticRenderer::detachPromotedObjects(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& profileLoad = ctx.profileLoad;
    auto& detachMs = ctx.detachMs;
    auto& phase = ctx.phase;
    auto& mod = ctx.mod;
    auto& nativeAreaGroups = ctx.graph.nativeAreaGroups;
    auto& routedDirectArea = ctx.graph.routedDirectArea;
    auto& promoted = *ctx.cls.promoted;
    auto& hiddenDetached = ctx.cls.hiddenDetached;
    auto& detachedMotionArrays = ctx.cls.detachedMotionArrays;
    auto& detachedMotionObjects = ctx.cls.detachedMotionObjects;
    auto& potatoStripped = ctx.cls.potatoStripped;
    auto& potatoOverlayIds = ctx.cls.potatoOverlayIds;
    auto& potatoBaked = ctx.cls.potatoBaked;

    phase.switchTo(profileLoad ? &detachMs : nullptr);
    if (!keepNativeDecorations_) {

        for (auto& guard : fontGuards_) {
            auto boundary = [&](bool left) {
                const auto edge = [left](const FontGuard::Root& r) {
                    return left ? r.rect.getMaxX() : -r.rect.getMinX();
                };
                std::ranges::sort(guard.roots, {}, edge);
                size_t sum = 0;
                for (const auto& r : guard.roots) {
                    sum += r.quads;
                    if (sum >= guard.budget) return edge(r);
                }
                return std::numeric_limits<float>::infinity();
            };
            const float left = boundary(true);
            const float right = -boundary(false);
            guard.safeWidth = right - left;
        }
        for (auto* array : ctx.pack.linkedGroups) removePromotedFromGroup(array, promoted);
        for (const auto& [group, route] : routedDirectArea) {
            if (!nativeAreaGroups.contains(group)) removePromotedFromGroup(route.direct, promoted);
        }
        for (auto* array : detachedMotionArrays) removePromotedFromGroup(array, detachedMotionObjects);

        if (auto* ui = layer->m_uiObjects; ui && ui->count()) {
            const auto before = ui->count();
            for (auto* object : CCArrayExt<GameObject*>(ui)) {
                if (promoted.contains(object)) layer->m_uiObjectPositions.erase(object->m_uniqueID);
            }
            removePromotedFromGroup(ui, promoted);
            for (auto& [_, members] : layer->m_visibilityGroups) {
                std::erase_if(members, [&](GameObject* object) {
                    return object && object->m_isUIObject && promoted.contains(object);
                });
            }
            if (profileLoad) {
                log::info("GPU UI detachment: {} of {} roots removed, {} position records left",
                          before - ui->count(), before, layer->m_uiObjectPositions.size());
            }
        }
        detachPromotedSections(layer, promoted);
        const auto recordDetached = [&](const auto& objects, bool fromSections) {
            for (auto* obj : objects) {
                if (!obj || !obj->m_hasDynamicallySaved) continue;
                if (fromSections) detachedSectionObjects_.insert(obj);
                detachedGroupObjects_.insert(obj);
            }
        };
        recordDetached(promoted.objects, true);
        recordDetached(detachedMotionObjects, false);
        if (hiddenDetached && !hiddenDetached->objects.empty()) {
            for (const auto& [group, route] : routedDirectArea) {
                if (!nativeAreaGroups.contains(group)) removePromotedFromGroup(route.direct, *hiddenDetached);
            }
            detachPromotedSections(layer, *hiddenDetached);
            recordDetached(hiddenDetached->objects, true);
        }
        for (auto* object : potatoBaked) detachPotatoSprites(*object);
        if (potatoStripped) {
            detachPromotedSections(layer, *potatoStripped);
            recordDetached(potatoStripped->objects, true);
            for (auto* object : potatoStripped->objects) detachPotatoSprites(*object);
            log::info("Stripped overlays: {} overlayIds={}", potatoStripped->objects.size(), potatoOverlayIds);
        }
        if (profileStages_ || mod->getLaunchFlag("frame-only") || mod->getLaunchFlag("setup-audit")) {
            size_t remaining = 0, strippedRemaining = 0;

            for (size_t x = 0; x < layer->m_sections.size(); ++x) {
                const auto* column = layer->m_sections[x];
                if (!column) continue;
                const auto& sizes = *layer->m_sectionSizes[x];
                for (size_t y = 0; y < column->size(); ++y) {
                    const auto* section = (*column)[y];
                    if (!section) continue;
                    const auto active = std::span(*section).first(static_cast<size_t>(sizes[y]));
                    remaining += std::ranges::count_if(active, [&](GameObject* obj) {
                        return obj && promoted.contains(obj);
                    });
                    if (potatoStripped) {
                        strippedRemaining += std::ranges::count_if(active, [&](GameObject* obj) {
                            return obj && potatoStripped->contains(obj);
                        });
                    }
                }
            }
            log::info("GPU section detachment: {} objects, {} remaining active Stock section entries",
                      promoted.objects.size(), remaining);
            if (hiddenDetached && !hiddenDetached->objects.empty()) {
                log::info("GPU hidden decoration detachment: {} objects", hiddenDetached->objects.size());
            }
            if (potatoStripped) log::info("Potato stripped sections: {} remaining active Stock entries", strippedRemaining);
        }
    }
}

void GpuStaticRenderer::buildComboRoutes(InitContext& ctx) {
    auto& phase = ctx.phase;
    auto& packMs = ctx.packMs;
    auto& profileLoad = ctx.profileLoad;
    auto& usedCombos = ctx.cls.usedCombos;
    auto& positionAnchorCandidates = ctx.cls.positionAnchorCandidates;
    auto& linkedGroupsByCombo = ctx.cls.linkedGroupsByCombo;
    phase.switchTo(profileLoad ? &packMs : nullptr);

    usedCombos.resize(comboCpu_.size());
    const auto pruneRoutes = [&](auto& routes) {
        for (auto& [key, combos] : routes) {
            std::erase_if(combos, [&](uint32_t index) { return !usedCombos[index]; });
        }
        std::erase_if(routes, [](const auto& entry) { return entry.second.empty(); });
    };
    if (!keepNativeDecorations_) {
        for (const auto& entry : linkedAreaCombos_) ctx.pack.linkedGroups.push_back(entry.first);
        for (const auto& entry : linkedVisualCombos_) ctx.pack.linkedGroups.push_back(entry.first);
    }
    pruneRoutes(groupToCombos_);
    pruneRoutes(linkedMotionCombos_);
    pruneRoutes(followYCombos_);
    pruneRoutes(linkedAreaCombos_);
    pruneRoutes(linkedVisualCombos_);

    std::unordered_map<int, std::unordered_set<CCArray*>> visuals;
    for (const auto& [object, lists] : ctx.graph.linkedAreaTargets) {
        for (const auto& list : lists) {
            if ((list.modes & areaModeBit(GJAreaActionType::Move)) && linkedAreaCombos_.contains(list.targets))
                linkedMoveRoutes_.insert(list.route);
            if ((list.modes & ~kAreaGeometry) && visuals[list.route].insert(list.targets).second) {
                if (const auto it = linkedVisualCombos_.find(list.targets); it != linkedVisualCombos_.end())
                    linkedVisuals_[list.route].push_back({list.pivot, it->second});
            }
        }
    }
    if (hasArea_) {
        for (const auto& [group, combos] : groupToCombos_) {

            const bool ordinary = ctx.graph.directAreaModes.contains(group);
            const auto routed = ctx.graph.routedDirectArea.find(group);
            if (!ordinary && routed == ctx.graph.routedDirectArea.end()) continue;
            for (const auto index : combos) {
                if (!comboCpu_[index].areaModes) continue;
                if (ordinary) areaGroupToCombos_[group].push_back(index);
                if (routed != ctx.graph.routedDirectArea.end()) {
                    const auto linked = linkedGroupsByCombo.find(index);
                    if (linked == linkedGroupsByCombo.end() || !std::ranges::contains(linked->second, group))
                        areaGroupToCombos_[-routed->second.route].push_back(index);
                }
            }
        }
    }

    if (areaJournalModes_) areaResetModes_.resize(comboCpu_.size());
    comboGpu_.resize(comboCpu_.size());
    replayCenters_.resize(comboCpu_.size());
    positionAnchorRoutes_.clear();
    positionAnchorRoutes_.reserve(positionAnchorCandidates.size());
    for (const auto [i, journaledTranslation, pollAlways] : positionAnchorCandidates) {
        const auto& combo = comboCpu_[i];
        if (!usedCombos[i] || !combo.rep || combo.anchorPose == AnchorPose::Full ||
            combo.anchorPose == AnchorPose::Position || combo.anchorPose == AnchorPose::Affine) continue;
        const bool areaMoved = combo.linkedArea || (combo.areaModes & areaModeBit(GJAreaActionType::Move)) != 0u;
        positionAnchorRoutes_.push_back({combo.rep, i, areaMoved, journaledTranslation, pollAlways});
    }
    comboRepRoutes_.assign(comboCpu_.size(), {});
    absoluteAnchorRoutes_.clear();
    poseAnchorRoutes_.clear();
    comboDirty_.resize(comboCpu_.size());
    dirtyCombos_.reserve(comboCpu_.size());
    for (uint32_t i = 0; i < comboCpu_.size(); ++i) {
        if (!usedCombos[i]) continue;
        const auto& combo = comboCpu_[i];
        if (combo.rep) {
            representativeCombos_.push_back(i);
            if (combo.anchorPose == AnchorPose::Affine) allAffineCombos_.push_back(i);
            auto& route = comboRepRoutes_[i];
            route.rep = combo.rep;
            route.anchorPose = combo.anchorPose;
            route.sampleActivation = combo.sampleActivation;
            route.linkedVisibility = combo.linkedVisibility;
            replayCenters_[i] = {combo.repStartX, combo.repStartY};
        }
        if (combo.anchorPose == AnchorPose::Position || combo.anchorPose == AnchorPose::Affine) {
            absoluteAnchorRoutes_.push_back({combo.rep, i, combo.sampleActivation, combo.absoluteAnchorPollAlways, false, combo.repStartX, combo.repStartY});
        } else if (combo.anchorPose != AnchorPose::None) {
            auto& route = poseAnchorRoutes_.emplace_back(PoseAnchorRoute{combo.rep, i, combo.anchorPose == AnchorPose::Full});
            route.pose.fill(std::numeric_limits<float>::quiet_NaN());
        }

        if (hasArea_ && (combo.areaModes || linkedGroupsByCombo.contains(i))) {
            comboRepRoutes_[i].hasArea = true;
            areaCombos_.push_back(i);
        }

        comboGpu_[i].opacity = 1.0f;
        comboGpu_[i].visible = combo.linkedVisibility ? 2u : 1u;
        comboGpu_[i].areaModes = combo.areaModes | (combo.journalsPosition ? 1u << 29 : 0u) | (combo.sampleActivation ? kComboSampledActivation : 0u);
    }

    std::ranges::sort(positionAnchorRoutes_, [](const auto& a, const auto& b) {
        if (a.pollAlways != b.pollAlways) return a.pollAlways;
        if (a.journaledTranslation != b.journaledTranslation) return !a.journaledTranslation;
        return std::less<>{}(a.rep, b.rep);
    });
    pollAlwaysAnchorCount_ = static_cast<size_t>(
        std::ranges::partition_point(positionAnchorRoutes_, [](const auto& r) { return r.pollAlways; }) -
        positionAnchorRoutes_.begin());
    positionAnchorByCombo_.assign(comboCpu_.size(), UINT32_MAX);
    positionAnchorDirty_.assign(positionAnchorRoutes_.size(), 0);
    dirtyPositionAnchors_.clear();
    dirtyPositionAnchors_.reserve(positionAnchorRoutes_.size() - pollAlwaysAnchorCount_);
    for (uint32_t ri = 0; ri < positionAnchorRoutes_.size(); ++ri) {
        positionAnchorByCombo_[positionAnchorRoutes_[ri].comboIndex] = ri;
    }
    pollAllPositionAnchorsNext_ = true;

    std::ranges::sort(absoluteAnchorRoutes_, [](const auto& a, const auto& b) {
        if (a.sampleActivation != b.sampleActivation) return a.sampleActivation;
        if (a.pollAlways != b.pollAlways) return a.pollAlways;
        return std::less<>{}(a.rep, b.rep);
    });
    sampleActivationAbsAnchorCount_ = static_cast<size_t>(
        std::ranges::partition_point(absoluteAnchorRoutes_, [](const auto& r) { return r.sampleActivation; }) -
        absoluteAnchorRoutes_.begin());
    pollAlwaysAbsAnchorCount_ = static_cast<size_t>(
        std::ranges::partition_point(absoluteAnchorRoutes_, [](const auto& r) { return r.sampleActivation || r.pollAlways; }) -
        absoluteAnchorRoutes_.begin());
    absoluteAnchorByCombo_.assign(comboCpu_.size(), UINT32_MAX);
    absoluteAnchorDirty_.assign(absoluteAnchorRoutes_.size(), 0);
    dirtyAbsoluteAnchors_.clear();
    dirtyAbsoluteAnchors_.reserve(absoluteAnchorRoutes_.size() - pollAlwaysAbsAnchorCount_);
    for (uint32_t ai = 0; ai < absoluteAnchorRoutes_.size(); ++ai) {
        absoluteAnchorByCombo_[absoluteAnchorRoutes_[ai].comboIndex] = ai;
    }
    std::ranges::sort(poseAnchorRoutes_, std::less<>{}, &PoseAnchorRoute::rep);
    groupOpacitySamples_.resize(kOpacityGroupCount);
    if (replayTransforms_) {
        pendingTransforms_.resize(comboCpu_.size());
        pendingTransformCombos_.reserve(comboCpu_.size());
        pendingComboBoundsFlags_.assign(comboCpu_.size(), 0);
    }
}

void GpuStaticRenderer::detachGroupRoutes(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& profileLoad = ctx.profileLoad;
    auto& packMs = ctx.packMs;
    auto& detachMs = ctx.detachMs;
    auto& phase = ctx.phase;
    auto& scaleGroups = ctx.graph.scaleGroups;
    auto& scaleJournal = ctx.graph.scaleJournal;
    auto& keyframeGroups = ctx.graph.keyframeGroups;
    auto& promoted = *ctx.cls.promoted;
    auto& hiddenDetached = ctx.cls.hiddenDetached;
    auto& potatoStripped = ctx.cls.potatoStripped;

    const size_t maxGroupIdx = std::max({
        layer->m_groups.size(),
        layer->m_staticGroups.size(),
        layer->m_optimizedGroups.size(),
    });
    moveArrayToCombos_.reserve(maxGroupIdx);
    rotArrayToGroup_.reserve(maxGroupIdx);
    scaleArrayToGroup_.reserve(std::min(maxGroupIdx, 3 * (scaleGroups.size() + keyframeGroups.size())));
    phase.switchTo(profileLoad ? &detachMs : nullptr);
    for (size_t g = 0; g < maxGroupIdx; ++g) {
        CCArray* gArr = (g < layer->m_groups.size()) ? layer->m_groups[g] : nullptr;
        CCArray* sArr = (g < layer->m_staticGroups.size()) ? layer->m_staticGroups[g] : nullptr;
        CCArray* oArr = (g < layer->m_optimizedGroups.size()) ? layer->m_optimizedGroups[g] : nullptr;
        const bool hadStatic = sArr && sArr->data && sArr->data->num > 0;
        const bool hadOptimized = oArr && oArr->data && oArr->data->num > 0;
        if (!keepNativeDecorations_) {
            const bool multi = gArr && gArr->count() > 1;
            removePromotedFromGroup(gArr, promoted);
            const unsigned beforeHidden = gArr ? gArr->count() : 0u;
            if (hiddenDetached && !hiddenDetached->objects.empty()) removePromotedFromGroup(gArr, *hiddenDetached);
            const bool removedHidden = gArr && gArr->count() < beforeHidden;

            if (multi && gArr->count() == 1 &&
                (removedHidden || static_cast<GameObject*>(gArr->objectAtIndex(0))->m_isUIObject)) {
                multiTargetGroups_.insert(static_cast<int>(g));
            }
            removePromotedFromGroup(sArr, promoted);
            removePromotedFromGroup(oArr, promoted);
            if (hiddenDetached && !hiddenDetached->objects.empty()) {
                removePromotedFromGroup(sArr, *hiddenDetached);
                removePromotedFromGroup(oArr, *hiddenDetached);
            }
            if (potatoStripped) {
                removePromotedFromGroup(gArr, *potatoStripped);
                removePromotedFromGroup(sArr, *potatoStripped);
                removePromotedFromGroup(oArr, *potatoStripped);
            }
        }

        if (scaleGroups.contains(static_cast<int>(g)) || (scaleJournal && keyframeGroups.contains(static_cast<int>(g)))) {
            for (auto* array : {gArr, sArr, oArr}) {
                if (array) scaleArrayToGroup_[array] = static_cast<int16_t>(g);
            }
        }
        const auto combos = groupToCombos_.find(static_cast<int16_t>(g));
        if (hadStatic && hadOptimized) {
            if (combos != groupToCombos_.end()) {
                auto& list = combos->second;
                const auto split = std::stable_partition(list.begin(), list.end(), [&](uint32_t cid) {
                    return !comboCpu_[cid].optimizedMove;
                });
                const auto staticCount = static_cast<size_t>(split - list.begin());
                const auto optimizedCount = list.size() - staticCount;
                if (staticCount) {
                    auto& route = moveArrayToCombos_[sArr];
                    route.ordinary = {list.data(), staticCount};
                    route.group = static_cast<int16_t>(g);
                } else moveArrayToCombos_.erase(sArr);
                if (optimizedCount) {
                    auto& route = moveArrayToCombos_[oArr];
                    route.ordinary = {list.data() + staticCount, optimizedCount};
                    route.group = static_cast<int16_t>(g);
                } else moveArrayToCombos_.erase(oArr);
            } else {
                moveArrayToCombos_.erase(sArr);
                moveArrayToCombos_.erase(oArr);
            }
        } else {
            for (auto* array : {sArr, oArr, gArr}) {
                if (!array || !array->data || array->data->num == 0) continue;
                if (combos != groupToCombos_.end()) {
                    auto& route = moveArrayToCombos_[array];
                    route.ordinary = combos->second;
                    route.group = static_cast<int16_t>(g);
                } else moveArrayToCombos_.erase(array);
                break;
            }
        }

        for (auto* array : {gArr, sArr, oArr}) {
            if (array && array->data && array->data->num > 0)
                rotArrayToGroup_[array] = static_cast<int16_t>(g);
        }
    }

    phase.switchTo(profileLoad ? &packMs : nullptr);

    std::vector<uint8_t> linked;
    for (const auto& [array, combos] : linkedMotionCombos_) {
        auto& route = moveArrayToCombos_[array];
        route.linked = combos;
        if (route.ordinary.empty()) continue;
        if (linked.empty()) linked.resize(comboCpu_.size());
        for (const auto id : combos) linked[id] = 1;
        auto& filtered = ordinaryMotionRoutes_.emplace_back();
        filtered.reserve(route.ordinary.size());
        for (const auto id : route.ordinary) if (!linked[id]) filtered.push_back(id);
        route.ordinary = filtered;
        for (const auto id : combos) linked[id] = 0;
    }

    std::vector<uint8_t> journaledCombo(comboCpu_.size(), 0);
    for (const auto& route : positionAnchorRoutes_) {
        if (route.journaledTranslation) journaledCombo[route.comboIndex] = 1;
    }
    const auto packCombo = [&](uint32_t idx, int16_t group) {
        const auto& c = comboCpu_[idx];
        uint16_t flags = 0;
        if (journaledCombo[idx]) flags |= kPackedJournaledTranslation;
        if (c.rep && c.rep->m_tempOffsetXRelated) flags |= kPackedFixedX;
        if (c.precisePivotRotation) flags |= kPackedPrecisePivot;
        if (!c.rep || c.anchorPose == AnchorPose::Full ||
            c.anchorPose == AnchorPose::Position || c.anchorPose == AnchorPose::Affine) {
            flags |= kPackedSkipAnchor;
            if (idx < absoluteAnchorByCombo_.size()) {
                const uint32_t ai = absoluteAnchorByCombo_[idx];
                if (ai != UINT32_MAX && ai >= pollAlwaysAbsAnchorCount_) flags |= kPackedDirtyAbsAnchor;
            }
        }
        return PackedComboRef{idx, groupVisitCount(c, group), flags};
    };

    flatMoveCombos_.clear();
    size_t totalMoveRefs = 0;
    for (const auto& [arr, route] : moveArrayToCombos_) totalMoveRefs += route.ordinary.size() + route.linked.size();
    flatMoveCombos_.reserve(totalMoveRefs);
    flatMoveRoutes_.build(moveArrayToCombos_.size(), [&](auto&& put) {
        for (const auto& [arr, route] : moveArrayToCombos_) {
            FlatMoveRoute flat{};
            flat.lnkStart = static_cast<uint32_t>(flatMoveCombos_.size());
            for (const uint32_t idx : route.linked) {
                flatMoveCombos_.push_back(packCombo(idx, 0));
            }
            flat.lnkCount = static_cast<uint32_t>(flatMoveCombos_.size()) - flat.lnkStart;
            flat.ordStart = static_cast<uint32_t>(flatMoveCombos_.size());
            for (const uint32_t idx : route.ordinary) {
                flatMoveCombos_.push_back(packCombo(idx, route.group));
            }
            flat.ordCount = static_cast<uint32_t>(flatMoveCombos_.size()) - flat.ordStart;
            if (flat.lnkCount || flat.ordCount) put(arr, flat);
        }
    });
    moveArrayToCombos_.clear();
    ordinaryMotionRoutes_.clear();

    const auto packRoutes = [&](auto& arrays, auto& routes, auto& refs, bool scaleOnly) {
        refs.clear();
        std::unordered_map<int16_t, FlatComboRange> ranges;
        ranges.reserve(arrays.size());
        routes.build(arrays.size(), [&](auto&& put) {
            for (const auto& [arr, group] : arrays) {
                const auto combos = groupToCombos_.find(group);
                if (combos == groupToCombos_.end()) continue;
                auto [it, inserted] = ranges.try_emplace(group);
                auto& range = it->second;
                if (inserted) {
                    range.start = static_cast<uint32_t>(refs.size());
                    for (const uint32_t idx : combos->second) {
                        if (!scaleOnly || comboCpu_[idx].scales) refs.push_back(packCombo(idx, group));
                    }
                    range.count = static_cast<uint32_t>(refs.size()) - range.start;
                }
                if (range.count) put(arr, range);
            }
        });
        arrays.clear();
    };
    packRoutes(rotArrayToGroup_, flatRotRoutes_, flatRotCombos_, false);
    packRoutes(scaleArrayToGroup_, flatScaleRoutes_, flatScaleCombos_, true);
}

std::generator<float> GpuStaticRenderer::packSprites(InitContext& ctx) {
    auto& mod = ctx.mod;
    auto& entries = ctx.cls.entries;
    auto& quadInputs = ctx.cls.quadInputs;
    auto& gradientTiles = ctx.cls.gradientTiles;
    auto& zeroQuad = ctx.stats.zeroQuad;
    auto& pendingBoundsCount = ctx.stats.pendingBoundsCount;
    auto& varianceSpriteCount = ctx.stats.varianceSpriteCount;
    auto& alignedGradientEdges = ctx.pack.alignedGradientEdges;
    auto& sortedBatches = ctx.pack.sortedBatches;
    auto& sortedKeys = ctx.pack.sortedKeys;
    auto& gpuSprites = ctx.pack.gpuSprites;
    auto& chunks = ctx.pack.chunks;
    auto& usedChannels = ctx.pack.usedChannels;

    alignedGradientEdges = gradientTiles.empty() ? 0 : alignGradientTileEdges(gradientTiles, entries, quadInputs);
    const auto colorRemap = packDenseColorSlots();
    sortedKeys = sortForInit(entries, sortedBatches);
    co_yield 95.3f;
    const auto entryAt = [&](size_t i) -> const SortEntry& {
        return entries[sortedKeys.empty() ? i : sortedKeys[i].entryIndex];
    };
    totalSprites_ = static_cast<uint32_t>(entries.size());
    cpuSprites_ = std::make_unique_for_overwrite<GpuSprite[]>(totalSprites_);
    gpuSprites = std::span(cpuSprites_.get(), totalSprites_);
    spriteObjIds_.resize(totalSprites_);
    spriteObjects_.resize(totalSprites_);
    spriteOrder_.resize(totalSprites_);
    auto seeds = std::make_unique_for_overwrite<ResetSeed[]>(replayTransforms_ ? totalSprites_ : 0);

    buildSectionBounds_ = !mod->getLaunchFlag("snapshot-scale-native-bounds");
    chunks = (entries.size() + kChunkSize - 1) / kChunkSize;
    const auto tiles = (entries.size() + kSectionTileSize - 1) / kSectionTileSize;
    const auto objectIds = std::span(spriteObjIds_);
    const auto spriteObjects = std::span(spriteObjects_);
    const auto orders = std::span(spriteOrder_);
    const auto reset = std::span(seeds.get(), replayTransforms_ ? totalSprites_ : 0u);
    const auto combos = std::span(comboCpu_);
    std::vector<uint32_t> comboSlotFlags(combos.size(), 0u);
    if (!reset.empty()) {
        const auto& g = ctx.graph;
        constexpr uint32_t areaRotScaleMask = areaModeBit(GJAreaActionType::Rotate) |
            areaModeBit(GJAreaActionType::Scale);
        for (size_t ci = 1; ci < combos.size(); ++ci) {
            auto& c = combos[ci];
            uint32_t flags = 0u;
            const bool anchored = c.anchorPose != AnchorPose::None;

            if (anchored || c.scales) {
                flags |= ResetSeed::slotCenter;
            }
            if (anchored || c.linkedArea || c.scales || c.journalsAreaScale || c.journalsAreaRotate ||
                (c.areaModes & areaRotScaleMask) != 0u || g.hasMirrorPortals) {
                flags |= ResetSeed::slotAngles;
            }
            if (anchored || c.linkedArea || c.scales || c.journalsAreaScale || c.tracksScaleBounds ||
                (c.areaModes & areaModeBit(GJAreaActionType::Scale)) != 0u) {
                flags |= ResetSeed::slotScale;
            }
            if ((c.areaModes & areaModeBit(GJAreaActionType::Fade)) != 0u) {
                flags |= ResetSeed::slotExtra;
            }
            for (const int16_t gid : c.groups) {
                const int group = gid;
                if (!(flags & ResetSeed::slotCenter) &&
                    (g.moveGroups.contains(group) || g.startupMoveGroups.contains(group) ||
                     g.groupFollowGroups.contains(group) ||
                     g.rotatingGroups.contains(group) || g.dynamicRotateGroups.contains(group) ||
                     g.scaleGroups.contains(group) || g.followYGroups.contains(group) ||
                     g.constrainedFollowYGroups.contains(group) ||
                     g.advancedFollowGroups.contains(group) || g.keyframeGroups.contains(group) ||
                     g.nativeMotionGroups.contains(group))) {
                    flags |= ResetSeed::slotCenter;
                }
                if (!(flags & ResetSeed::slotAngles) &&
                    (g.rotatingGroups.contains(group) || g.dynamicRotateGroups.contains(group) ||
                     g.scaleGroups.contains(group) || g.keyframeGroups.contains(group) ||
                     g.nativeMotionGroups.contains(group))) {
                    flags |= ResetSeed::slotAngles;
                }
                if (!(flags & ResetSeed::slotScale) &&
                    (g.scaleGroups.contains(group) || g.keyframeGroups.contains(group) ||
                     g.nativeMotionGroups.contains(group))) {
                    flags |= ResetSeed::slotScale;
                }
            }
            c.savesCenter = (flags & ResetSeed::slotCenter) != 0u;
            comboSlotFlags[ci] = flags;
        }
    }
    co_yield 95.45f;
    const auto comboSlots = std::span<const uint32_t>(comboSlotFlags);
    const auto& enterRotationState = ctx.graph.enterRotationState;
    const bool hasMirrorPortals = ctx.graph.hasMirrorPortals;
    const auto workers = initWorkerCount(tiles, 128);
    std::array<std::bitset<kColorChannelCount>, kMaxInitWorkers> workerChannels{};
    std::array<size_t, kMaxInitWorkers> workerZeroQuads{};
    struct PackedRange {
        uint32_t words = 0, positions = 0;
        std::vector<uint32_t> clocks, pending, held;
    };
    std::array<PackedRange, kMaxInitWorkers> packed;

    const auto fpControl = captureFpControl();
    const auto packRange = [=, &entryAt, &sortedKeys, &quadInputs, &workerChannels, &workerZeroQuads,
                            &packed, &enterRotationState](size_t worker, size_t batch, size_t batches) {
        auto& range = packed[worker];
        const WorkerFp workerFp(fpControl);
        std::bitset<kColorChannelCount> channels;
        size_t zeroQuads = 0;

        const size_t begin = tiles * worker / workers;
        const size_t count = tiles * (worker + 1) / workers - begin;
        for (auto tile = begin + count * batch / batches; tile < begin + count * (batch + 1) / batches; ++tile) {
            const auto first = tile * kSectionTileSize;
            const auto end = std::min(first + kSectionTileSize, gpuSprites.size());
            for (auto i = first; i < end; ++i) {
                const auto& entry = entryAt(i);
                const auto& sprite = entry.sprite;
                gpuSprites[i] = sprite;
                zeroQuads += buildSpriteQuad(gpuSprites[i], entry, quadInputs[entry.quadIndex]);
                constexpr auto replayFlags = kOwnKeyframeAxes | kPendingHeldFrame;
                const auto extra = (sprite.colorChannel & ~replayFlags) - kColorChannelCount;
                if (extra < colorRemap.size()) gpuSprites[i].colorChannel = colorRemap[extra] | (sprite.colorChannel & replayFlags);
                if (entry.pendingHeldObject) range.held.push_back(static_cast<uint32_t>(i));
                if (entry.pendingBoundsObject || entry.varianceObject) range.pending.push_back(static_cast<uint32_t>(i));
                objectIds[i] = entry.objId;
                spriteObjects[i] = entry.sourceObject;
                orders[i] = sortedKeys.empty() ? atlasOrderKey(entry.zOrder, entry.drawOrder) : sortedKeys[i].order;
                if (!reset.empty()) {

                    const auto roundScale = [](float x) {
                        if (!std::isfinite(x) || std::abs(x) >= 1e6f) return x;
                        return static_cast<float>(static_cast<int>(std::roundf(x * 1000.0f))) / 1000.0f;
                    };
                    const auto& s = gpuSprites[i];
                    auto& seed = reset[i];
                    if (combos[s.comboIndex].journalsPosition && (s.flags & 16u)) ++range.positions;

                    const auto pose = combos[s.comboIndex].anchorPose;
                    const bool anchored = pose != AnchorPose::None &&
                        (pose != AnchorPose::Axes || !(s.colorChannel & kOwnKeyframeAxes));
                    seed = {{s.liveCenter[0], s.liveCenter[1]}, {s.scale[0], s.scale[1]},
                            {roundScale(s.scale[0]), roundScale(s.scale[1])},
                            {s.liveAngle, s.boundsFactorOrAngles[0]},
                            {entry.checkpointBaseAngles[0], entry.checkpointBaseAngles[1]},
                            {s.rotationOffset[0], s.rotationOffset[1]}, {s.cachedScale[0], s.cachedScale[1]},
                            s.positionOffset[0], s.cachedColor, s.beforeAreaColor,
                            (anchored ? ResetSeed::absolutePose : 0u) |
                            (entry.resetDetailAffine ? ResetSeed::resetDetailAffine : 0u)};
                    const bool animated = usesInlineAnimation(s.radius) || s.radius == kRotatingChildWithReplayAxes ||
                                          s.radius == kSyncedSpriteWithReplayAxes;
                    if (s.comboIndex || animated) {
                        uint32_t slotFlags = comboSlots[s.comboIndex];
                        const uint32_t journalFlags = s.blendAndOpacity & kSpriteJournalAreaRotate;
                        const bool rotating = s.radius == -9.0f || s.radius == -13.0f;
                        const bool synced = s.radius == -10.0f;
                        const uint32_t enterCh = (s.flags >> 16u) & 127u;
                        const bool enterWritesAngle = enterCh != 0u &&
                            (journalFlags == kSpriteEnterResetsAngle ||
                             (enterCh - 1u < kEnterChannelCount && enterRotationState[enterCh - 1u]));
                        if (rotating || synced || enterWritesAngle || hasMirrorPortals ||
                            journalFlags == kSpriteJournalAreaRotate || journalFlags == kSpriteJournalAreaScale ||
                            (s.flags & 1024u) != 0u) {
                            slotFlags |= ResetSeed::slotAngles;
                        }
                        if ((s.flags & 1024u) != 0u || journalFlags == kSpriteJournalAreaScale) {
                            slotFlags |= ResetSeed::slotScale;
                        }
                        if (synced || (enterCh != 0u && (s.flags & kExactEdgeFade))) {
                            slotFlags |= ResetSeed::slotExtra;
                        }
                        uint32_t slotWords = 2u;
                        if (slotFlags & ResetSeed::slotCenter) slotWords += 4u;
                        if (slotFlags & ResetSeed::slotAngles) slotWords += 4u;
                        if (slotFlags & ResetSeed::slotScale) slotWords += 4u;
                        if (slotFlags & ResetSeed::slotExtra) slotWords += 2u;
                        seed.route |= slotFlags | range.words;
                        range.words += slotWords;
                    } else {
                        seed.route |= ResetSeed::noSlot;
                    }
                    if (animated && s.radius != kRotatingDecorationChild && s.radius != kRotatingChildWithFixedBounds)
                        range.clocks.push_back(static_cast<uint32_t>(i));
                }
                channels[sprite.baseColorAndVariance & kSpriteColorMask] = true;
            }
        }
        workerChannels[worker] |= channels;
        workerZeroQuads[worker] += zeroQuads;
    };
    constexpr size_t batchSize = 256 * 1024;
    const size_t batches = ctx.staged ? std::max<size_t>(1, (totalSprites_ + batchSize - 1) / batchSize) : 1;
    for (size_t batch = 0; batch < batches; ++batch) {
        runInitWorkers(workers, [&](size_t worker) { packRange(worker, batch, batches); });
        if (batch + 1 < batches) co_yield 95.45f + 0.4f * static_cast<float>(batch + 1) / batches;
    }
    for (const auto& channels : workerChannels) usedChannels |= channels;
    for (const auto count : workerZeroQuads) zeroQuad += count;
    for (const auto& range : denseColorRanges_) {
        if (range.sourceSlot < kColorChannelCount) usedChannels[range.sourceSlot] = true;
    }
    for (const auto& range : packed) for (auto i : range.held) {
        const auto& entry = entryAt(i);
        ctx.pack.held.push_back({entry.pendingHeldObject, entry.pendingHeldSprite,
            quadInputs[entry.quadIndex].transform, i, entry.boundsRadius});
    }
    std::vector<SpriteQuadInput>().swap(quadInputs);
    co_yield 95.9f;
    if (hasArrivalSort_) {

        std::vector<uint32_t> state((totalSprites_ + 127u) / 128u);
        for (const auto& batch : sortedBatches) {
            const auto end = batch.first + batch.count;
            for (uint32_t i = batch.first; i < end;) {
                const auto& first = entryAt(i);
                if (!first.splitRoot) { ++i; continue; }
                auto j = i + 1;
                while (j < end && entryAt(j).zOrder == first.zOrder) ++j;
                if (entryAt(j - 1).splitRoot != first.splitRoot) {
                    detailDepths_.push_back({i, j});
                    for (auto k = i; k < j; ++k) {
                        const auto page = k / 128u;
                        if (!state[page]) {
                            state[page] = static_cast<uint32_t>(state.size());
                            state.resize(state.size() + 4u * 128u);
                            arrivalSlots_ += 128u;
                        }
                        const auto offset = state[page] + (k % 128u) * 4u;
                        state[offset + 2] = entryAt(k).sectionSlot;
                    }
                }
                i = j;
            }
        }
        arrivalSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(arrivalSsbo_);
        ComputeBackend::upload(state.size() * sizeof(uint32_t), state.data(), BufferUsage::DeviceCopy);
        ComputeBackend::bindUpload({});
    }
    co_yield 96.f;
    buildSectionBounds(gpuSprites, sortedBatches);
    co_yield 96.25f;
    if (!reset.empty()) {
        saveSectionSnapshot(initialSections_);
        std::vector<std::array<uint32_t, 2>> clocks;
        std::vector<bool> seen(initialAnimationState_.size());
        auto saveClock = [&](uint32_t index) {
            if (seen[index]) return;
            seen[index] = true;
            clocks.push_back({index, initialAnimationState_[index]});
        };

        std::array<uint32_t, kMaxInitWorkers> bases{};
        for (size_t w = 0; w < workers; ++w) {
            bases[w] = checkpointWords_;
            checkpointWords_ += packed[w].words;
            areaPositionCount_ += packed[w].positions;
            for (auto i : packed[w].clocks) {
                const auto& s = gpuSprites[i];
                const bool animatedScale = (s.radius == kSyncedSpriteWithReplayAxes || s.radius == kRotatingChildWithReplayAxes) &&
                    (s.blendAndOpacity & kSpriteJournalAreaRotate) == kSpriteJournalAreaScale;
                const auto index = static_cast<uint32_t>(s.localP[animationClockSlot(s, animatedScale, s.baseColorAndVariance & kSpriteAudioScale)]);
                if (s.radius == kRotatingChildWithReplayAxes) {
                    clocks.push_back({(index + 1) | 0x80000000u, initialAnimationState_[index]});
                    clocks.push_back({(index + 2) | 0x80000000u, 0u});
                } else if (s.radius == kSyncedSpriteWithReplayAxes) {
                    saveClock(initialAnimationState_[index]);
                    saveClock(index + 2);
                } else {
                    saveClock(index);
                }
            }
        }
        runInitWorkers(workers, [&](size_t w) {
            if (!bases[w] || !packed[w].words) return;
            const size_t first = tiles * w / workers * kSectionTileSize;
            const size_t end = std::min(reset.size(), tiles * (w + 1) / workers * kSectionTileSize);
            for (auto i = first; i < end; ++i) {
                auto& route = reset[i].route;
                if ((route & ResetSeed::slotOffsetMask) != ResetSeed::noSlot) route += bases[w];
            }
        });
        clockCount_ = static_cast<uint32_t>(clocks.size());
        ComputeBackend::bindUpload(resetSeedSsbo_);
        ComputeBackend::uploadSubData(0, reset.size_bytes(), reset.data());
        if (clockCount_) {
            resetClockSsbo_ = ComputeBackend::createBuffer();
            ComputeBackend::bindUpload(resetClockSsbo_);
            ComputeBackend::upload(clocks.size() * sizeof(clocks.front()), clocks.data(), BufferUsage::Static);
        }
        ComputeBackend::bindUpload({});
    }
    if (pendingBoundsCount || varianceSpriteCount) {
        pendingBounds_.reserve(pendingBoundsCount);
        varianceSprites_.reserve(varianceSpriteCount);
        for (const auto& range : packed) for (auto i : range.pending) {
            const auto& entry = entryAt(i);
            if (auto* pending = entry.pendingBoundsObject) pendingBounds_.push_back({pending, i});
            if (auto* source = entry.varianceObject) varianceSprites_.emplace_back(i, source);
        }
    }
}

void GpuStaticRenderer::registerPendingHeldFrames(InitContext& ctx) {
    for (const auto& input : ctx.pack.held) {
        auto* sprite = input.sprite;
        pendingHeldFrames_[input.object].push_back({sprite, sprite->getParent(), sprite->getTexture(),
            sprite->getTextureRect().size, sprite->getContentSize(), sprite->getOffsetPosition(),
            sprite->getAnchorPointInPoints(), input.transform, input.index, input.boundsRadius});
    }
    if (!pendingHeldFrames_.empty()) {
        uint32_t first = UINT32_MAX, last = 0;
        for (const auto& [root, quads] : pendingHeldFrames_) {
            first = std::min(first, root->m_uID);
            last = std::max(last, root->m_uID);
        }
        const size_t span = size_t{last} - first + 1;
        if (span <= pendingHeldFrames_.size() * 32 + 4096) {
            firstPendingHeldId_ = first;
            pendingHeldById_.resize(span);
            for (const auto& [root, quads] : pendingHeldFrames_) pendingHeldById_[root->m_uID - first] = root;
        }
        setHeldFrameHook(true);
        log::info("GPU held-frame candidates: {}", pendingHeldFrames_.size());
    }
}

void GpuStaticRenderer::indexReplayRoots(InitContext& ctx) {
    auto& sampledAffineObjects = ctx.cls.sampledAffineObjects;
    auto& promoted = *ctx.cls.promoted;
    auto& nativeObjectsWithReplayedVisuals = ctx.cls.nativeObjectsWithReplayedVisuals;
    auto& nativeOverflowText = ctx.cls.nativeOverflowText;
    auto& nativeOrderMotion = ctx.cls.nativeOrderMotion;
    auto& potatoStripped = ctx.cls.potatoStripped;
    auto& potatoNativeGlows = ctx.cls.potatoNativeGlows;
    auto& allowColorSprites = ctx.cls.allowColorSprites;
    auto& allowGlow = ctx.cls.allowGlow;
    auto& replayedAudio = ctx.stats.replayedAudio;
    auto& replayedGameplay = ctx.stats.replayedGameplay;
    auto& replayedAnchors = ctx.stats.replayedAnchors;
    auto& replayedShadedDetails = ctx.stats.replayedShadedDetails;
    auto& promotedColorSprites = ctx.stats.promotedColorSprites;
    auto& promotedGlow = ctx.stats.promotedGlow;
    auto& usedChannels = ctx.pack.usedChannels;

    std::vector<const CCNode*> roots;
    roots.reserve(promotedCount_ + promotedGlow + promotedColorSprites);
    for (auto* obj : promoted.objects) {
        roots.push_back(obj);
        if (allowColorSprites && obj->m_colorSprite) roots.push_back(obj->m_colorSprite);
        if (allowGlow && obj->m_glowSprite) roots.push_back(obj->m_glowSprite);
    }
    if (potatoStripped) {
        for (auto* obj : potatoStripped->objects) {
            roots.push_back(obj);
            if (obj->m_colorSprite) roots.push_back(obj->m_colorSprite);
            if (obj->m_glowSprite) roots.push_back(obj->m_glowSprite);
        }
    }
    auto& suppressedRoots = ctx.pack.suppressedRoots;
    suppressedRoots.reserve(nativeObjectsWithReplayedVisuals.size() * 2);
    for (auto* obj : nativeObjectsWithReplayedVisuals) {
        for (auto* sprite : {static_cast<CCSprite*>(obj), allowColorSprites ? obj->m_colorSprite : nullptr,
                             allowGlow ? obj->m_glowSprite : nullptr}) {
            if (!sprite) continue;
            roots.push_back(sprite);

            if (keepNativeDecorations_ || sampledAffineObjects.contains(obj) ||
                nativeOverflowText.contains(obj) || nativeOrderMotion.contains(obj)) continue;

            suppressedRoots.push_back(sprite);
        }
    }
    roots.insert(roots.end(), potatoNativeGlows.begin(), potatoNativeGlows.end());
    indexPromotedRoots(roots, ctx.pack.held);
    if (!suppressedRoots.empty()) {
        suppressAttachmentById_.resize(promotedRootsById_.size());
        for (const auto* root : suppressedRoots) {
            const auto index = root->m_uID - firstPromotedRootId_;
            if (index < promotedRootsById_.size() && promotedRootsById_[index] == root) {
                suppressAttachmentById_[index] = 1;
            } else {
                suppressAttachmentOverflow_.push_back(root);
            }
        }
        std::ranges::sort(suppressAttachmentOverflow_, std::less<>{});
    }
    log::info("GPU visual replay: gameplay={}, anchors={}, audioScale={}, shadedDetails={}",
              replayedGameplay, replayedAnchors, replayedAudio, replayedShadedDetails);
    for (const auto& slot : extraColorSlots_) {
        if (slot.baseSlot < kColorChannelCount) usedChannels[slot.baseSlot] = true;
        if (slot.opacitySlot < kColorChannelCount) usedChannels[slot.opacitySlot] = true;
    }
    for (size_t id = 1; id < usedChannels.size(); ++id) {
        if (usedChannels[id]) activeColorChannels_.push_back(static_cast<int>(id));
    }
}

void GpuStaticRenderer::buildNodeGroups(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& shaderTypes = ctx.shaderTypes;
    auto& basicEnterChannels = ctx.graph.basicEnterChannels;
    auto& potatoNativeGlows = ctx.cls.potatoNativeGlows;
    auto& potatoGlowBatches = ctx.cls.potatoGlowBatches;
    auto& sortedBatches = ctx.pack.sortedBatches;
    const auto fontAtlasMayOverflow = [&ctx](const CCSpriteBatchNode* batch) { return ctx.fontAtlasMayOverflow(batch); };

    for (const auto& [batch, first, count] : sortedBatches) {
        auto* texture = batch->getTexture();
        nodeGroups_.push_back(NodeBatchGroup{
            batch,
            texture->getName(),
            batch->getBlendFunc(),
            texture->hasPremultipliedAlpha(),
            first,
            count,
        });
        nodeGroups_.back().nativeAtlasOnOverflow = !fixRenderBugs_ && fontAtlasMayOverflow(batch);
    }

    const bool basicEnterInShaderRoutes = shaderTypes != 0 && std::ranges::any_of(enterChannels_, [&](int channel) {
        return basicEnterChannels[channel];
    });

    if (!basicEnterInShaderRoutes) {
        for (auto* parent : {layer->m_objectLayer, layer->m_inShaderObjectLayer, layer->m_aboveShaderObjectLayer}) {
            if (!parent || !parent->getChildren()) continue;
            for (auto* child : CCArrayExt<CCNode*>(parent->getChildren())) {
                auto* batch = typeinfo_cast<CCSpriteBatchNode*>(child);
                if (!batch || !batch->getTextureAtlas() || !batch->getTexture() || !batch->getShaderProgram() ||
                    std::ranges::any_of(nodeGroups_, [batch](const auto& group) { return group.targetBatch == batch; })) continue;
                nodeGroups_.push_back(NodeBatchGroup{batch});
                ++liveOnlyBatches_;
            }
        }
    }
    for (auto* batch : potatoGlowBatches) {
        if (std::ranges::none_of(nodeGroups_, [batch](const auto& group) { return group.targetBatch == batch; })) {
            nodeGroups_.push_back(NodeBatchGroup{batch});
            ++liveOnlyBatches_;
        }
    }
    if (stripGlow_) log::info("Stripped native glow: {} atlas roots suppressed", potatoNativeGlows.size());

    std::ranges::sort(nodeGroups_, std::less<>{}, &NodeBatchGroup::targetBatch);
}

std::generator<float> GpuStaticRenderer::uploadReplayBuffers(InitContext& ctx, bool useStitch, bool usePatches) {
    auto& initStart = ctx.initStart;
    auto& profileLoad = ctx.profileLoad;
    auto& packMs = ctx.packMs;
    auto& uploadMs = ctx.uploadMs;
    auto& spriteUploadMs = ctx.spriteUploadMs;
    auto& frameStoresMs = ctx.frameStoresMs;
    auto& phase = ctx.phase;
    auto& count = ctx.count;
    auto& storageLimit = ctx.storageLimit;
    auto& entries = ctx.cls.entries;
    auto& liveRoots = ctx.cls.liveRoots;
    auto& sortedKeys = ctx.pack.sortedKeys;
    auto& gpuSprites = ctx.pack.gpuSprites;
    auto& chunks = ctx.pack.chunks;

    const auto entryAt = [&](size_t i) -> const SortEntry& {
        return entries[sortedKeys.empty() ? i : sortedKeys[i].entryIndex];
    };
    if (replayTransforms_) {

        std::vector<std::vector<uint32_t>> spritesByCombo(comboCpu_.size());
        for (uint32_t i = 0; i < totalSprites_; ++i) {
            const auto& sprite = gpuSprites[i];
            if (sprite.comboIndex && (sprite.flags & 16u) != 0u) {
                spritesByCombo[sprite.comboIndex].push_back(i);
            }
        }
        co_yield 97.2f;
        std::vector<uint32_t> replayIndices;
        replayIndices.reserve(totalSprites_ + 1);
        replaySpriteRanges_.resize(comboCpu_.size());

        if (areaPositionCount_) replayIndices.push_back(totalSprites_ - 1u);
        const auto append = [&](bool positions) {
            for (size_t i = 0; i < spritesByCombo.size(); ++i) {
                if (comboCpu_[i].journalsPosition != positions) continue;
                auto& indices = spritesByCombo[i];
                auto& combo = comboCpu_[i];

                if (positions && combo.linkedArea && combo.journalsAreaRotate &&
                    indices.size() > 1 && indices.size() <= kChunkSize) {
                    const auto& routes = ctx.graph.linkedAreaTargets;
                    const auto single = [&](uint32_t index) {
                        auto it = routes.find(spriteObjects_[index]);
                        return it != routes.end() && it->second.size() == 1;
                    };
                    if (std::ranges::all_of(indices, single)) {
                        std::ranges::sort(indices, {}, [&](uint32_t index) {
                            return routes.at(spriteObjects_[index]).front().targetIndex;
                        });
                        combo.orderedLinkedRotate = true;
                    }
                }
                replaySpriteRanges_[i] = {static_cast<uint32_t>(replayIndices.size()) | (positions ? 0x80000000u : 0u),
                                          static_cast<uint32_t>(indices.size())};
                replayIndices.insert(replayIndices.end(), indices.begin(), indices.end());
            }
        };
        if (areaPositionCount_) append(true);
        append(false);

        for (auto& [effect, routes] : areaSideRoutes_) {
            for (auto& [combo, bias] : routes) {
                const auto range = replaySpriteRanges_[combo];
                bias = totalSprites_ + areaPositionCount_ - (range.start & 0x7fffffffu);
                areaPositionCount_ += range.count;
            }
        }
        checkpointWords_ += 2 * areaPositionCount_;
        log::info("GPU reset: {} sprites, {} seed bytes, {} bytes per checkpoint", totalSprites_,
                  totalSprites_ * sizeof(ResetSeed), (checkpointWords_ + clockCount_) * sizeof(uint32_t));
        phase.switchTo(profileLoad ? &uploadMs : nullptr);
        co_yield 97.45f;
        transformStepSsbo_ = ComputeBackend::createBuffer();
        replayChunkSsbo_ = ComputeBackend::createBuffer();
        replayIndexSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(replayIndexSsbo_);
        ComputeBackend::upload(replayIndices.size() * sizeof(uint32_t),
                     replayIndices.data(), BufferUsage::Static);
        scaleOffsetSsbo_ = ComputeBackend::createBuffer();
        const std::vector<std::array<float, 2>> zeroScaleOffsets(std::max(totalSprites_ + areaPositionCount_, uint32_t{1}), {0.0f, 0.0f});
        ComputeBackend::bindUpload(scaleOffsetSsbo_);
        ComputeBackend::upload(zeroScaleOffsets.size() * sizeof(std::array<float, 2>),
                     zeroScaleOffsets.data(), BufferUsage::Dynamic);
    }

    ComputeBackend::bindUpload({});
    co_yield 97.6f;
    phase.switchTo(profileLoad ? &spriteUploadMs : nullptr);
    if (hasRandomEnter_) {

        std::vector<uint32_t> roots(totalSprites_);
        std::unordered_map<GameObject*, uint32_t> sourceIndices;
        for (size_t i = 0; i < totalSprites_; ++i) {
            auto* object = entryAt(i).randomEnterObject;
            if (!object) continue;
            if (keepNativeDecorations_) {
                const auto [at, inserted] = sourceIndices.try_emplace(
                    object, static_cast<uint32_t>(randomEnterAngleSources_.size()));
                if (inserted) randomEnterAngleSources_.push_back(object);
                roots[i] = at->second;
            } else {
                roots[i] = static_cast<uint32_t>(object->m_uniqueID);
            }
        }
        randomEnterSeed_ = static_cast<uint32_t>(initStart.time_since_epoch().count());
        randomEnterRootsSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(randomEnterRootsSsbo_);
        ComputeBackend::upload(roots.size() * sizeof(uint32_t), roots.data(), BufferUsage::Static);
        log::info("GPU Enter compatibility: random direction input={}",
                  keepNativeDecorations_ ? "stock latches" : "independent GPU RNG");
    }
    ComputeBackend::bindUpload({});
    co_yield 97.75f;
    std::vector<SortEntry>().swap(entries);
    std::vector<SortKey>().swap(sortedKeys);
    co_yield 97.9f;
    spriteSsbo_ = ComputeBackend::createBuffer();
    ComputeBackend::bindUpload(spriteSsbo_);
    ComputeBackend::upload(std::max(gpuSprites.size(), size_t{1}) * sizeof(GpuSprite),
                 gpuSprites.empty() ? nullptr : gpuSprites.data(), BufferUsage::Static);
    phase.switchTo(profileLoad ? &packMs : nullptr);
    ComputeBackend::bindUpload({});
    co_yield 98.6f;
    if (useStitch) stitchRanges_.reserve(nodeGroups_.size());
    promotedChunks_.reserve(chunks + nodeGroups_.size() + 2 * detailDepths_.size());
    auto ordered = detailDepths_.begin();
    for (const auto& group : nodeGroups_) {
        const auto end = group.spriteOffset + group.spriteCount;
        const auto flags = chunkFlagsForGroup(group, shaderLevel_);

        for (auto first = group.spriteOffset; first < end;) {
            auto limit = std::min(first + kChunkSize, end);
            uint32_t tag = flags;
            if (ordered != detailDepths_.end()) {
                if (first < ordered->first) limit = std::min(limit, ordered->first);
                else {
                    limit = std::min(limit, ordered->end);
                    tag |= kOrderedDetailChunk;
                    if (limit == ordered->end) ++ordered;
                }
            }
            promotedChunks_.push_back({first | tag, limit});
            first = limit;
        }
    }
    totalChunks_ = static_cast<uint32_t>(promotedChunks_.size());

    const auto remaining = static_cast<size_t>(count) - promotedCount_;
    const auto maxQuads = static_cast<size_t>(storageLimit) / sizeof(ccV3F_C4B_T2F_Quad) - totalSprites_;
    stockQuadCapacity_ = std::min(maxQuads, std::clamp(std::bit_ceil(remaining), size_t{4096}, size_t{32768}));
    orderedChunkCapacity_ = std::max<size_t>(1, totalChunks_ + stockQuadCapacity_ * 2);
    orderedChunks_.reserve(orderedChunkCapacity_);
    if (hasEnter_ || ordinaryEdgeFade_ || hasRotatingDecorations_ || syncedFramesSsbo_ || hasArrivalSort_) {
        phase.switchTo(profileLoad ? &uploadMs : nullptr);
        promotedChunkSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(promotedChunkSsbo_);
        ComputeBackend::upload(promotedChunks_.size() * sizeof(OrderedChunk),
                     promotedChunks_.data(), BufferUsage::Static);
        phase.switchTo(profileLoad ? &packMs : nullptr);
    }
    ComputeBackend::bindUpload({});
    co_yield 98.7f;
    if (!liveRoots.empty()) indexLiveSpriteRoots(liveRoots);
    co_yield 98.85f;

    buildColorDependencies();

    standardBatchProgram_ = CCShaderCache::sharedShaderCache()->programForKey(kCCShader_PositionTextureColor);
    standardBatchMvpLoc_ = -1;
    if (standardBatchProgram_ && !standardBatchProgram_->m_bUsesTime &&
        standardBatchProgram_->m_uUniforms[kCCUniformPMatrix] == -1 &&
        standardBatchProgram_->m_uUniforms[kCCUniformMVMatrix] == -1 &&
        standardBatchProgram_->m_uUniforms[kCCUniformMVPMatrix] >= 0) {
        standardBatchMvpLoc_ = standardBatchProgram_->m_uUniforms[kCCUniformMVPMatrix];
    }

    phase.switchTo(profileLoad ? &uploadMs : nullptr);
    groupSsbo_ = ComputeBackend::createBuffer();
    if (usePatches) comboPatchSsbo_ = ComputeBackend::createBuffer();
    ComputeBackend::bindUpload(groupSsbo_);
    ComputeBackend::upload(comboGpu_.size() * sizeof(GroupComboGpuState), comboGpu_.data(), BufferUsage::Dynamic);
    initializeGroupBuffer_ = false;
    quadIndices_ = ComputeBackend::createQuadIndices(kIndexedQuadLimit);
    phase.switchTo(profileLoad ? &frameStoresMs : nullptr);
    for (auto& buffers : frameBuffers_) {
        buffers.vertices = ComputeBackend::createBuffer();
        buffers.commands = ComputeBackend::createBuffer();
        buffers.orderedChunks.handle = ComputeBackend::createBuffer();
        buffers.color.handle = ComputeBackend::createBuffer();
        buffers.blend.handle = ComputeBackend::createBuffer();
        if (hasArea_) buffers.area.handle = ComputeBackend::createBuffer();
        if (areaJournalModes_) buffers.areaJournal.handle = ComputeBackend::createBuffer();
        if (hasEnter_) buffers.enter.handle = ComputeBackend::createBuffer();
        if (useStitch) {
            buffers.stitchedCommands = ComputeBackend::createBuffer();
            buffers.stitchRanges.handle = ComputeBackend::createBuffer();
            buffers.stitchedIndices = ComputeBackend::createBuffer();
        }
        allocateFrameBuffers(buffers);
        buffers.uploadedQuads.reserve(stockQuadCapacity_);
        buffers.atlasUploads.resize(nodeGroups_.size());

        ComputeBackend::setupDraw(buffers, quadIndices_);
    }
    ComputeBackend::bindUpload({});
}

}
#endif
