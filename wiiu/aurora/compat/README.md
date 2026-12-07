# Aurora compatibility headers for Wii U

Aurora (`aurora-main`) depends on libraries that are not available on Cafe OS, or are
not worth building there. This directory replaces them with small headers. It sits in
front of the normal include path only in the Wii U build. Every other platform uses the
real libraries.

| Header | Stands in for | How |
| --- | --- | --- |
| `fmt/*.h` | {fmt} | `namespace fmt = std` over C++20 `<format>`/`<print>`. It also covers fmt's `format_as` extension point. |
| `absl/*` | Abseil containers/hash | `std::unordered_map`/`set` with an `absl::Hash` that honours `AbslHashValue`. |
| `tracy/Tracy.hpp` | Tracy profiler | No-op macros (Tracy is compiled out everywhere it is not wanted). |
| `xxhash.h` | xxHash | Our own 64/128-bit hash behind the xxHash entry points Aurora uses. The values differ from real xxHash, which is fine because they are only used as in-process cache keys on Wii U. |
| `SDL3/*` | SDL3 | The few types and calls Aurora's GX layers touch; implemented by the Wii U platform layer. |
| `webgpu/*` | Dawn's WebGPU headers | Declarations only. The GX2 backend implements them (see `../gx2`). |

None of this is Nintendo code, and none of it is copied from the libraries it replaces.
