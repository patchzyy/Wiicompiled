#pragma once
// put in front of the game's code in the program that says what the c++ states. it is built without optimization, so
// every access happens once and in its place. only a copy of a fixed size would still be done in pieces: here the size
// goes to the log as it is written.
#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" {
__attribute__((nothrow)) void* exam_copy(void* to, const void* from, size_t size);
__attribute__((nothrow)) void* exam_move(void* to, const void* from, size_t size);
__attribute__((nothrow)) void* exam_set(void* to, int value, size_t size);
}
namespace std {
using ::exam_copy;
using ::exam_move;
using ::exam_set;
}
#define memcpy exam_copy
#define memmove exam_move
#define memset exam_set
