#pragma once

// Key cap button prompts for keyboard players: while the keyboard and mouse were used last, the button prompts of
// the menu font and the Controller Options panel show the keys the player bound ([Controls] in ps2x_settings.ini)
// on key caps in the style of the game's own prompts: black glossy caps, lettered in the game's font in each
// button's colour. Drawn into the decoded textures before their upload (gs_d3d11_backend.cpp applyTexturePatches).

#include <cstdint>

namespace ps2gs::keycaps
{
    // For the 512x256 textures' cache keys: changes when the prompts switch (0 the controller's, 1 / 2 the
    // keyboard's, 2 once the font page's glyphs are known), so those textures are decoded again.
    int state();
    // A 512x256 texture as decoded (RGBA, PS2 alpha 0..128), `hash` its id. Returns true when it drew key caps into
    // it (the controller prompt patches are then left out).
    bool apply(uint64_t hash, uint32_t *pixels);
}
