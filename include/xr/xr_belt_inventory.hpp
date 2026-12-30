#pragma once

#include "xr/xr_belt_stock.hpp"
#include "game/game_handler.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"

namespace wowee::xr {
inline BeltStock beltInventory(const game::GameHandler& game) {
    const auto* layouts = pipeline::getActiveDBCLayout();
    const auto* layout = layouts ? layouts->getLayout("Spell") : nullptr;
    auto* assets = game.services().assetManager;
    const auto dbc = assets ? assets->loadDBC("Spell.dbc") : nullptr;
    if (!layout || !dbc || !dbc->isLoaded()) return {{},true};
    uint32_t effect[3], power[3];
    for (int i=0;i<3;++i) {
        effect[i]=layout->field("Effect"+std::to_string(i));
        power[i]=layout->field("EffectMiscValue"+std::to_string(i));
        if (std::max(effect[i],power[i])>=dbc->getFieldCount()) return {{},true};
    }
    return readBeltStock(game,[&](uint32_t spell) {
        BeltEffect e;
        const auto row=dbc->findRecordById(spell);
        if (row>=0) {
            for (int i=0;i<3;++i)
                e.add(dbc->getUInt32(row,effect[i]),dbc->getUInt32(row,power[i]));
        }
        return e;
    });
}
} // namespace wowee::xr
