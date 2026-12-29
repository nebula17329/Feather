#pragma once

#include <algorithm>
#include <array>

namespace gdopti::ios {
template<class Emitter, class Player>
bool isPlayerEmitter(Emitter* emitter, const Player* player) {
    if (!player) return false;

    const std::array emitters{player->m_playerGroundParticles, player->m_trailingParticles,
        player->m_shipClickParticles, player->m_vehicleGroundParticles, player->m_ufoClickParticles,
        player->m_robotBurstParticles, player->m_dashParticles, player->m_swingBurstParticles1,
        player->m_swingBurstParticles2, player->m_landParticles0, player->m_landParticles1};
    return std::ranges::find(emitters, emitter) != emitters.end() ||
        (player->m_particleSystems && player->m_particleSystems->containsObject(emitter));
}

template<class Node, class Emitter, class Layer>
bool stripEmitter(Node* parent, Emitter* emitter, Layer* layer) {
    for (auto* node = parent; node; node = node->m_pParent) {
        if (node == layer->m_player1 || node == layer->m_player2) return false;
        if (node == layer)
            return !isPlayerEmitter(emitter, layer->m_player1) && !isPlayerEmitter(emitter, layer->m_player2);
    }
    return false;
}

constexpr bool particleBarrier(bool emitter, bool grid, bool children) {
    return !emitter || grid || children;
}
}
