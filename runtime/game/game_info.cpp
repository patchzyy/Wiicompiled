#include "game_info.h"

#include "generated/RuntimeConfig.h"

extern const GameInfo kGame = {
    RuntimeConfig::GAME_ID,   RuntimeConfig::ENTRY_POINT, RuntimeConfig::STACK_TOP,
    RuntimeConfig::SDA_BASE,  RuntimeConfig::SDA2_BASE,
};
