#include "game_info.h"
#include "rel_modules.h"

const GameInfo kGame{"TSTP01", 0x80004000, 0x80300000, 0x80200000, 0x80210000};

std::span<const RelModule> RelModules() { return {}; }
