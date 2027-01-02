#pragma once
#include "ir.h"

// several words in guest order. numbered apart from ir.h so both can grow. F_HOST: a is a valid host pointer.
// sz 8 = two words in one access.
// sz 16 or 32 = saved registers: one access inside a 4 KiB page, else one per word in rising order.
// v2 has nothing wider than 16 bytes and uses two of those, the lower one first.
enum WideOp : u8 { O_LDW = 200, O_STW };
// saved registers without values, they go straight from or to the context at lab
enum { F_CTX = 64 };
