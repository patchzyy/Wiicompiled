// gx2-repro: replays one captured draw (capture.bin, see ../CMakeLists.txt) with bare GX2 calls,
// many times per frame, and reports on the log when the GPU stops retiring work.
//
// Each line of sd:/wiiu/apps/Wiicompiled/repro.txt is a variant; they run in turn (seconds= each,
// the last one until HOME) until one hangs the GPU. Words on a line:
//   reps=<n>       draws per frame (default 16)
//   seconds=<n>    run time before the next variant (default 15)
//   gamedepth      keep the game's depth test (GEQUAL; nothing passes against WHB's cleared 1)
//   gamectx[=a-b]  start each frame from the game's register state (shadow words a to b, hex,
//                  default all), then bind the capture's shaders, buffers and textures
//   gameview       keep the game's viewport and scissor (with gamectx)
//   nocull         draw both faces
//   ps=<i>:<hex>   replace 32-bit word i (decimal) of the pixel program; may be repeated
//   texmips=<loc>:<n>  give pixel texture <loc> only n mip levels (descriptor rebuilt)
//   textile=<loc>:<mode>  re-lay pixel texture <loc> out in GX2 tile mode <mode>, contents zeroed
//   psreg=<i>:<hex>  the same for the GX2PixelShader register words (0 = sq_pgm_resources_ps)
//   dummy=vs|ps|both  move ALU writes to R123 (Mesa's "dummy" register, above NUM_GPRS) to a
//                  real register: R<NUM_GPRS>, with NUM_GPRS raised by one
//   name=<text>    only a label for the log
//   fillrt         fill the uncompressed (render target) textures with 0xff
//   zoom=<f>       scale the projection's x and y rows, to bring off-screen geometry into view
//   shift=<f>      add to the projected y (in NDC, after zoom), for the same reason
// After frame 0 the TV colour buffer is read back and the pixels that differ from the clear colour
// are counted (hardware only: Cemu does not write render targets back to memory). Without drawn
// pixels a run says nothing about the pixel shader.
// The replay's own register state is written to ctx_repro.bin after the first frame.
// Log lines go to OSReport and, with udp_log.txt next to the game, over UDP port 4405 like the
// game's log (wiiu/tools/udp_log_listen.py). They are also written to repro.log next to it.

#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/context.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/texture.h>
#include <gx2/sampler.h>
#include <whb/gfx.h>
#include <whb/proc.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr const char* Folder = "/vol/external01/wiiu/apps/Wiicompiled/";

int g_socket = -1;
sockaddr_in g_target{};

void open_udp_log() {
  char target[64] = {};
  FILE* file = std::fopen((std::string(Folder) + "udp_log.txt").c_str(), "rb");
  if (file == nullptr) {
    return;
  }
  std::fread(target, 1, sizeof(target) - 1, file);
  std::fclose(file);
  for (char& c : target) {
    if (c == 13 || c == 10 || c == 32 || c == 9) {
      c = 0;
    }
  }
  in_addr address{};
  const bool unicast = inet_aton(target, &address) != 0;
  g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (g_socket < 0) {
    return;
  }
  const int enable = 1;
  setsockopt(g_socket, SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable));
  g_target.sin_family = AF_INET;
  g_target.sin_port = htons(4405);
  g_target.sin_addr.s_addr = unicast ? address.s_addr : htonl(INADDR_BROADCAST);
}

void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log(const char* fmt, ...) {
  char line[512];
  va_list args;
  va_start(args, fmt);
  int n = std::vsnprintf(line, sizeof(line) - 1, fmt, args);
  va_end(args);
  n = std::min<int>(n, sizeof(line) - 2);
  line[n++] = '\n';
  line[n] = 0;
  OSReport("%s", line);
  // Also to the SD card, closed after each line so that a hang does not lose it.
  static bool started = false;
  if (FILE* file = std::fopen((std::string(Folder) + "repro.log").c_str(), started ? "ab" : "wb")) {
    std::fwrite(line, 1, n, file);
    std::fclose(file);
    started = true;
  }
  if (g_socket >= 0) {
    sendto(g_socket, line, n, 0, reinterpret_cast<const sockaddr*>(&g_target), sizeof(g_target));
  }
}

void* gpu_copy(const void* data, uint32_t size, uint32_t alignment) {
  void* copy = MEMAllocFromDefaultHeapEx(std::max<uint32_t>(size, 4), std::max<uint32_t>(alignment, 4));
  if (copy != nullptr && size != 0) {
    std::memcpy(copy, data, size);
    DCFlushRange(copy, size);
  }
  return copy;
}

struct UniformBlock {
  bool pixel;
  uint32_t location, size;
  void* data;
};
struct Texture {
  bool pixel;
  uint32_t location;
  GX2Texture texture;
  GX2Sampler sampler;
};
struct Capture {
  GX2ShaderMode mode = GX2_SHADER_MODE_UNIFORM_BLOCK;
  GX2VertexShader vs{};
  GX2PixelShader ps{};
  GX2FetchShader fs{};
  uint32_t state[16] = {};
  std::vector<UniformBlock> blocks;
  std::vector<Texture> textures;
  uint32_t indexCount = 0, indexU32 = 0, baseVertex = 0, instances = 1;
  void* indices = nullptr;
  uint32_t passWidth = 854, passHeight = 480;
  // The game's full register state just before the draw (GX2ShadowState, as the GPU wrote it).
  std::vector<uint8_t> context;
};

struct Reader {
  const uint8_t* p;
  const uint8_t* end;
  uint32_t u32() {
    uint32_t v = 0;
    if (p + 4 <= end) {
      std::memcpy(&v, p, 4);
    }
    p += 4;
    return v;
  }
  const uint8_t* bytes(uint32_t n) {
    const uint8_t* at = p;
    p += n;
    return at;
  }
};

bool load_capture(Capture& c) {
  FILE* file = std::fopen((std::string(Folder) + "capture.bin").c_str(), "rb");
  if (file == nullptr) {
    log("repro: no capture.bin");
    return false;
  }
  std::vector<uint8_t> data;
  uint8_t buffer[16384];
  for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), file)) > 0;) {
    data.insert(data.end(), buffer, buffer + n);
  }
  std::fclose(file);
  log("repro: capture.bin is %u bytes", static_cast<unsigned>(data.size()));

  Reader r{data.data(), data.data() + data.size()};
  const uint8_t* vsProgram = nullptr;
  const uint8_t* psProgram = nullptr;
  const uint8_t* fsProgram = nullptr;
  while (r.p + 8 <= r.end) {
    char tag[5] = {};
    std::memcpy(tag, r.bytes(4), 4);
    const uint32_t size = r.u32();
    Reader chunk{r.p, r.p + size};
    r.p += size;
    const std::string t = tag;
    if (t == "MODE") {
      c.mode = static_cast<GX2ShaderMode>(chunk.u32());
    } else if (t == "VSH ") {
      std::memcpy(&c.vs, chunk.p, std::min<uint32_t>(size, sizeof(c.vs)));
    } else if (t == "VSP ") {
      vsProgram = chunk.p;
    } else if (t == "PSH ") {
      std::memcpy(&c.ps, chunk.p, std::min<uint32_t>(size, sizeof(c.ps)));
    } else if (t == "PSP ") {
      psProgram = chunk.p;
    } else if (t == "FSH ") {
      std::memcpy(&c.fs, chunk.p, std::min<uint32_t>(size, sizeof(c.fs)));
    } else if (t == "FSP ") {
      fsProgram = chunk.p;
    } else if (t == "STAT") {
      for (uint32_t i = 0; i < 16 && i * 4 < size; ++i) {
        c.state[i] = chunk.u32();
      }
    } else if (t == "UBLK") {
      UniformBlock b{};
      b.pixel = chunk.u32() != 0;
      b.location = chunk.u32();
      b.size = chunk.u32();
      b.data = gpu_copy(chunk.bytes(b.size), b.size, 256);
      c.blocks.push_back(b);
    } else if (t == "TEXT") {
      Texture tex{};
      tex.pixel = chunk.u32() != 0;
      tex.location = chunk.u32();
      const uint32_t textureSize = chunk.u32();
      std::memcpy(&tex.texture, chunk.bytes(textureSize), std::min<uint32_t>(textureSize, sizeof(tex.texture)));
      const uint32_t samplerSize = chunk.u32();
      std::memcpy(&tex.sampler, chunk.bytes(samplerSize), std::min<uint32_t>(samplerSize, sizeof(tex.sampler)));
      auto& surface = tex.texture.surface;
      const uint32_t imageSize = chunk.u32();
      surface.image = gpu_copy(chunk.bytes(imageSize), imageSize, surface.alignment);
      const uint32_t mipSize = chunk.u32();
      surface.mipmaps = mipSize != 0 ? gpu_copy(chunk.bytes(mipSize), mipSize, surface.alignment) : nullptr;
      c.textures.push_back(tex);
    } else if (t == "INDX") {
      c.indexCount = chunk.u32();
      c.indexU32 = chunk.u32();
      c.baseVertex = chunk.u32();
      c.instances = chunk.u32();
      const uint32_t bytes = c.indexCount * (c.indexU32 ? 4 : 2);
      c.indices = gpu_copy(chunk.bytes(bytes), bytes, 256);
    } else if (t == "CTXS") {
      c.context.assign(chunk.p, chunk.p + size);
    } else if (t == "PASS") {
      c.passWidth = chunk.u32();
      c.passHeight = chunk.u32();
    }
  }
  if (vsProgram == nullptr || psProgram == nullptr || fsProgram == nullptr || c.indices == nullptr) {
    log("repro: the capture is incomplete");
    return false;
  }
  // The structs' pointers belonged to the game; only the programs are needed (uniform block mode).
  c.vs.program = gpu_copy(vsProgram, c.vs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
  c.ps.program = gpu_copy(psProgram, c.ps.size, GX2_SHADER_PROGRAM_ALIGNMENT);
  c.fs.program = gpu_copy(fsProgram, c.fs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
  c.vs.uniformBlockCount = c.vs.uniformVarCount = c.vs.initialValueCount = c.vs.loopVarCount = 0;
  c.vs.samplerVarCount = c.vs.attribVarCount = 0;
  c.vs.uniformBlocks = nullptr;
  c.vs.uniformVars = nullptr;
  c.vs.initialValues = nullptr;
  c.vs.loopVars = nullptr;
  c.vs.samplerVars = nullptr;
  c.vs.attribVars = nullptr;
  std::memset(&c.vs.gx2rBuffer, 0, sizeof(c.vs.gx2rBuffer));
  c.ps.uniformBlockCount = c.ps.uniformVarCount = c.ps.initialValueCount = c.ps.loopVarCount = 0;
  c.ps.samplerVarCount = 0;
  c.ps.uniformBlocks = nullptr;
  c.ps.uniformVars = nullptr;
  c.ps.initialValues = nullptr;
  c.ps.loopVars = nullptr;
  c.ps.samplerVars = nullptr;
  std::memset(&c.ps.gx2rBuffer, 0, sizeof(c.ps.gx2rBuffer));
  log("repro: vs %u bytes (resources %08x), ps %u bytes (resources %08x, db_shader_control %08x), fs %u bytes, "
      "%u uniform blocks, %u textures, %u indices, pass %ux%u",
      c.vs.size, c.vs.regs.sq_pgm_resources_vs, c.ps.size, c.ps.regs.sq_pgm_resources_ps,
      c.ps.regs.db_shader_control, c.fs.size, static_cast<unsigned>(c.blocks.size()),
      static_cast<unsigned>(c.textures.size()), c.indexCount, c.passWidth, c.passHeight);
  // Each copy was flushed from the CPU cache (gpu_copy); the GPU's caches are invalidated per
  // range. (A whole-memory invalidate with the CPU flag makes the CPU walk 4 GiB of cache lines.)
  GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, c.vs.program, c.vs.size);
  GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, c.ps.program, c.ps.size);
  GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, c.fs.program, c.fs.size);
  for (const auto& b : c.blocks) {
    GX2Invalidate(GX2_INVALIDATE_MODE_UNIFORM_BLOCK, b.data, b.size);
  }
  for (const auto& t : c.textures) {
    GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, t.texture.surface.image, t.texture.surface.imageSize);
    if (t.texture.surface.mipmaps != nullptr) {
      GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, t.texture.surface.mipmaps, t.texture.surface.mipmapSize);
    }
  }
  log("repro: loaded");
  return true;
}

struct Options {
  uint32_t reps = 16;
  uint32_t seconds = 15;
  std::string text;
  std::vector<std::pair<uint32_t, uint32_t>> psWords, psRegs, texMips, texTile;
  bool dummyVs = false, dummyPs = false;
  // The game draws with reversed depth (GEQUAL against a cleared 0); WHB clears depth to 1, so by
  // default the replay tests depth ALWAYS and every covered pixel runs the pixel shader.
  bool gameDepth = false;
  bool gameContext = false;
  bool gameView = false, noCull = false, fillTargets = false;
  float zoom = 1.f, shift = 0.f;
  uint32_t contextFrom = 0, contextTo = sizeof(GX2ShadowState) / 4;
};

Options parse_options(const char* line) {
  Options o;
  o.text = line;
  char word[64];
  int used = 0;
  for (; std::sscanf(line, "%63s%n", word, &used) == 1; line += used) {
    const std::string w = word;
    if (w.rfind("reps=", 0) == 0) {
      o.reps = std::strtoul(word + 5, nullptr, 10);
    } else if (w.rfind("gamectx", 0) == 0) {
      o.gameContext = true;
      if (w.size() > 8 && w[7] == '=') {
        char* end = nullptr;
        o.contextFrom = std::strtoul(word + 8, &end, 16);
        if (end != nullptr && *end == '-') {
          o.contextTo = std::strtoul(end + 1, nullptr, 16);
        }
      }
    } else if (w == "gameview") {
      o.gameView = true;
    } else if (w == "nocull") {
      o.noCull = true;
    } else if (w == "fillrt") {
      o.fillTargets = true;
    } else if (w.rfind("ps=", 0) == 0 || w.rfind("psreg=", 0) == 0) {
      char* end = nullptr;
      const uint32_t index = std::strtoul(word + w.find('=') + 1, &end, 10);
      const uint32_t value = *end == ':' ? std::strtoul(end + 1, nullptr, 16) : 0;
      (w[2] == '=' ? o.psWords : o.psRegs).emplace_back(index, value);
    } else if (w.rfind("texmips=", 0) == 0 || w.rfind("textile=", 0) == 0) {
      char* end = nullptr;
      const uint32_t location = std::strtoul(word + 8, &end, 10);
      const uint32_t value = *end == ':' ? std::strtoul(end + 1, nullptr, 10) : 0;
      (w[3] == 'm' ? o.texMips : o.texTile).emplace_back(location, value);
    } else if (w.rfind("dummy=", 0) == 0) {
      o.dummyVs = w == "dummy=vs" || w == "dummy=both";
      o.dummyPs = w == "dummy=ps" || w == "dummy=both";
    } else if (w.rfind("name=", 0) == 0) {
      o.text = w.substr(5);
    } else if (w.rfind("zoom=", 0) == 0) {
      o.zoom = std::strtof(word + 5, nullptr);
    } else if (w.rfind("shift=", 0) == 0) {
      o.shift = std::strtof(word + 6, nullptr);
    } else if (w == "gamedepth") {
      o.gameDepth = true;
    } else if (w.rfind("seconds=", 0) == 0) {
      o.seconds = std::strtoul(word + 8, nullptr, 10);
    } else {
      log("repro: unknown option '%s'", word);
    }
  }
  return o;
}

std::vector<Options> load_variants() {
  std::vector<Options> variants;
  if (FILE* file = std::fopen((std::string(Folder) + "repro.txt").c_str(), "rb")) {
    char line[2048];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
      line[std::strcspn(line, "\r\n")] = 0;
      if (line[0] != 0) {
        variants.push_back(parse_options(line));
      }
    }
    std::fclose(file);
  }
  if (variants.empty()) {
    variants.emplace_back();
  }
  return variants;
}

GX2ContextState* g_gameContext = nullptr;

// Loads the game's registers (the chosen range; the rest stay as WHB's TV context has them), then
// points colour and depth at WHB's TV buffers again.
void apply_game_context(const Capture& c, const Options& o) {
  if (c.context.size() < sizeof(GX2ShadowState)) {
    return;
  }
  if (g_gameContext == nullptr) {
    g_gameContext = static_cast<GX2ContextState*>(
        MEMAllocFromDefaultHeapEx(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT));
    GX2SetupContextStateEx(g_gameContext, TRUE);
  }
  // Start from the TV context's current registers, overlay the game's in [from, to).
  GX2ContextState* tv = WHBGfxGetTVContextState();
  DCInvalidateRange(tv, sizeof(GX2ShadowState));
  auto* dst = reinterpret_cast<uint32_t*>(&g_gameContext->shadowState);
  std::memcpy(dst, &tv->shadowState, sizeof(GX2ShadowState));
  const auto* game = reinterpret_cast<const uint32_t*>(c.context.data());
  for (uint32_t i = o.contextFrom; i < o.contextTo && i < sizeof(GX2ShadowState) / 4; ++i) {
    dst[i] = game[i];
  }
  DCFlushRange(g_gameContext, sizeof(GX2ShadowState));
  GX2SetContextState(g_gameContext);
  GX2SetColorBuffer(WHBGfxGetTVColourBuffer(), GX2_RENDER_TARGET_0);
  GX2SetDepthBuffer(WHBGfxGetTVDepthBuffer());
}

void write_own_context() {
  GX2DrawDone();
  GX2ContextState* tv = WHBGfxGetTVContextState();
  DCInvalidateRange(tv, sizeof(GX2ShadowState));
  if (FILE* file = std::fopen((std::string(Folder) + "ctx_repro.bin").c_str(), "wb")) {
    std::fwrite(&tv->shadowState, 1, sizeof(GX2ShadowState), file);
    std::fclose(file);
    log("repro: wrote ctx_repro.bin");
  }
}

void draw_capture(const Capture& c, const Options& o) {
  if (o.gameContext) {
    apply_game_context(c, o);
  }
  GX2SetShaderMode(c.mode);
  GX2SetFetchShader(&c.fs);
  GX2SetVertexShader(&c.vs);
  GX2SetPixelShader(&c.ps);
  for (const auto& b : c.blocks) {
    if (b.pixel) {
      GX2SetPixelUniformBlock(b.location, b.size, b.data);
    } else {
      GX2SetVertexUniformBlock(b.location, b.size, b.data);
    }
  }
  for (const auto& t : c.textures) {
    if (t.pixel) {
      GX2SetPixelTexture(&t.texture, t.location);
      GX2SetPixelSampler(&t.sampler, t.location);
    } else {
      GX2SetVertexTexture(&t.texture, t.location);
      GX2SetVertexSampler(&t.sampler, t.location);
    }
  }
  const uint32_t* s = c.state;
  GX2SetCullOnlyControl(static_cast<GX2FrontFace>(s[1]), !o.noCull && s[2], !o.noCull && s[3]);
  GX2SetDepthOnlyControl(s[4], s[5], o.gameDepth ? static_cast<GX2CompareFunction>(s[6]) : GX2_COMPARE_FUNC_ALWAYS);
  if (s[8]) {
    GX2SetBlendControl(GX2_RENDER_TARGET_0, static_cast<GX2BlendMode>(s[9]), static_cast<GX2BlendMode>(s[10]),
                       static_cast<GX2BlendCombineMode>(s[11]), TRUE, static_cast<GX2BlendMode>(s[12]),
                       static_cast<GX2BlendMode>(s[13]), static_cast<GX2BlendCombineMode>(s[14]));
  }
  GX2SetTargetChannelMasks(static_cast<GX2ChannelMask>(s[15]), GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                           GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                           GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA);
  GX2SetColorControl(GX2_LOGIC_OP_COPY, s[8] ? 1 : 0, FALSE, TRUE);
  GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.f);
  if (!o.gameView) {
    GX2SetViewport(0.f, 0.f, static_cast<float>(c.passWidth), static_cast<float>(c.passHeight), 0.f, 1.f);
    GX2SetScissor(0, 0, c.passWidth, c.passHeight);
  }
  for (uint32_t i = 0; i < o.reps; ++i) {
    GX2DrawIndexedEx(static_cast<GX2PrimitiveMode>(s[0]), c.indexCount,
                     c.indexU32 ? GX2_INDEX_TYPE_U32 : GX2_INDEX_TYPE_U16, c.indices, c.baseVertex, c.instances);
  }
}

// Rewrites the destination of every ALU instruction that writes R123 to `reg`; returns how many.
// Program words are little-endian, as the GPU reads them.
uint32_t redirect_dummy(void* program, uint32_t size, uint32_t reg) {
  auto* words = static_cast<uint32_t*>(program);
  const uint32_t count = size / 4;
  const auto get = [&](uint32_t i) { return __builtin_bswap32(words[i]); };
  uint32_t changed = 0;
  for (uint32_t cf = 0; 2 * cf + 1 < count; ++cf) {
    const uint32_t w0 = get(2 * cf), w1 = get(2 * cf + 1);
    if (((w1 >> 28) & 3) < 2) {
      if ((w1 >> 21) & 1) {
        break; // END_OF_PROGRAM
      }
      continue;
    }
    uint32_t slot = w0 & 0x3fffff;
    const uint32_t end = slot + ((w1 >> 18) & 0x7f) + 1;
    int literals = -1; // highest literal channel read by the current group
    while (slot < end && 2 * slot + 1 < count) {
      const uint32_t a0 = get(2 * slot), a1 = get(2 * slot + 1);
      const bool op3 = ((a1 >> 15) & 7) != 0;
      const uint32_t sources[3][2] = {{a0 & 0x1ff, (a0 >> 10) & 3}, {(a0 >> 13) & 0x1ff, (a0 >> 23) & 3},
                                      {op3 ? a1 & 0x1ff : 0, (a1 >> 10) & 3}};
      for (const auto& src : sources) {
        if (src[0] == 253) {
          literals = std::max<int>(literals, static_cast<int>(src[1]));
        }
      }
      const bool writes = op3 || ((a1 >> 4) & 1) != 0;
      if (writes && ((a1 >> 21) & 0x7f) == 123) {
        words[2 * slot + 1] = __builtin_bswap32((a1 & ~(0x7fu << 21)) | (reg << 21));
        ++changed;
      }
      ++slot;
      if (a0 >> 31) { // last in its group: literals follow, two per slot
        if (literals >= 0) {
          slot += literals / 2 + 1;
        }
        literals = -1;
      }
    }
  }
  DCFlushRange(program, size);
  GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, program, size);
  return changed;
}

void change_data(Capture& c, const Options& o) {
  if (o.dummyVs) {
    const uint32_t reg = c.vs.regs.sq_pgm_resources_vs & 0xff;
    const uint32_t n = redirect_dummy(c.vs.program, c.vs.size, reg);
    c.vs.regs.sq_pgm_resources_vs = (c.vs.regs.sq_pgm_resources_vs & ~0xffu) | (reg + 1);
    log("repro: vs: %u writes to R123 now go to R%u", n, reg);
  }
  if (o.dummyPs) {
    const uint32_t reg = c.ps.regs.sq_pgm_resources_ps & 0xff;
    const uint32_t n = redirect_dummy(c.ps.program, c.ps.size, reg);
    c.ps.regs.sq_pgm_resources_ps = (c.ps.regs.sq_pgm_resources_ps & ~0xffu) | (reg + 1);
    log("repro: ps: %u writes to R123 now go to R%u", n, reg);
  }
  for (const auto& [index, value] : o.psWords) {
    if (index < c.ps.size / 4) {
      static_cast<uint32_t*>(c.ps.program)[index] = __builtin_bswap32(value);
    }
  }
  for (const auto& [index, value] : o.psRegs) {
    if (index < sizeof(c.ps.regs) / 4) {
      reinterpret_cast<uint32_t*>(&c.ps.regs)[index] = value;
    }
  }
  if (!o.psWords.empty()) {
    DCFlushRange(c.ps.program, c.ps.size);
    GX2Invalidate(GX2_INVALIDATE_MODE_SHADER, c.ps.program, c.ps.size);
  }
  for (auto& b : c.blocks) {
    if ((o.zoom == 1.f && o.shift == 0.f) || b.location != 1) {
      continue;
    }
    // Uniform block 1 starts with a vec4, then the projection rows, as little-endian floats.
    auto* words = static_cast<uint32_t*>(b.data);
    for (int i = 4; i < 12; ++i) {
      uint32_t bits = __builtin_bswap32(words[i]);
      float value;
      std::memcpy(&value, &bits, 4);
      value = value * o.zoom + (i == 11 ? o.shift : 0.f);
      std::memcpy(&bits, &value, 4);
      words[i] = __builtin_bswap32(bits);
    }
    DCFlushRange(b.data, b.size);
    GX2Invalidate(GX2_INVALIDATE_MODE_UNIFORM_BLOCK, b.data, b.size);
  }
  for (auto& t : c.textures) {
    auto& surface = t.texture.surface;
    for (const auto& [location, mips] : o.texMips) {
      if (!t.pixel || t.location != location || mips == 0) continue;
      surface.mipLevels = mips;
      t.texture.viewFirstMip = 0;
      t.texture.viewNumMips = mips;
      GX2InitTextureRegs(&t.texture);
      log("repro: texture %u: %u mip level(s), regs %08x %08x %08x %08x %08x", location, mips,
          t.texture.regs[0], t.texture.regs[1], t.texture.regs[2], t.texture.regs[3], t.texture.regs[4]);
    }
    for (const auto& [location, mode] : o.texTile) {
      if (!t.pixel || t.location != location) continue;
      const uint32_t oldMode = surface.tileMode;
      surface.tileMode = static_cast<GX2TileMode>(mode);
      surface.image = nullptr;
      surface.mipmaps = nullptr;
      GX2CalcSurfaceSizeAndAlignment(&surface);
      std::vector<uint8_t> zeros(std::max(surface.imageSize, surface.mipmapSize), 0);
      surface.image = gpu_copy(zeros.data(), surface.imageSize, surface.alignment);
      if (surface.mipmapSize != 0) {
        surface.mipmaps = gpu_copy(zeros.data(), surface.mipmapSize, surface.alignment);
        GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.mipmaps, surface.mipmapSize);
      }
      GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.image, surface.imageSize);
      GX2InitTextureRegs(&t.texture);
      log("repro: texture %u: tile mode %u -> %u, image %u + mips %u bytes, pitch %u, regs %08x %08x %08x %08x %08x",
          location, oldMode, static_cast<uint32_t>(surface.tileMode), surface.imageSize, surface.mipmapSize,
          surface.pitch, t.texture.regs[0], t.texture.regs[1], t.texture.regs[2], t.texture.regs[3],
          t.texture.regs[4]);
    }
    if (o.fillTargets && surface.format == GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8) {
      std::memset(surface.image, 0xff, surface.imageSize);
      DCFlushRange(surface.image, surface.imageSize);
      GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, surface.image, surface.imageSize);
    }
  }
}

void count_pixels() {
  const auto& surface = WHBGfxGetTVColourBuffer()->surface;
  GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, surface.image, surface.imageSize);
  GX2DrawDone();
  DCInvalidateRange(surface.image, surface.imageSize);
  const auto* words = static_cast<const uint32_t*>(surface.image);
  // The last word of the first row's tile region may be drawn on: the clear colour is the majority.
  uint32_t clear = 0, votes = 0;
  const uint32_t count = surface.imageSize / 4;
  for (uint32_t i = 0; i < count; ++i) {
    if (votes == 0) {
      clear = words[i];
    }
    votes += words[i] == clear ? 1 : -1;
  }
  uint32_t drawn = 0;
  for (uint32_t i = 0; i < count; ++i) {
    drawn += words[i] != clear;
  }
  log("repro: drawn pixels %u of %u (most common %08x; includes tiling padding)", drawn, count, clear);
}

// Waits for the GPU to retire everything submitted; false after two seconds.
bool wait_gpu() {
  const OSTime target = GX2GetLastSubmittedTimeStamp();
  const OSTime start = OSGetTime();
  while (GX2GetRetiredTimeStamp() < target) {
    if (OSGetTime() - start > static_cast<OSTime>(OSSecondsToTicks(2))) {
      return false;
    }
    OSSleepTicks(OSMicrosecondsToTicks(200));
  }
  return true;
}

} // namespace

int main(int, char**) {
  WHBProcInit();
  open_udp_log();
  log("repro: starting");
  WHBGfxInit();
  const std::vector<Options> variants = load_variants();
  size_t variant = 0;
  Capture capture;
  bool loaded = false;
  OSTime start = 0, lastReport = 0;
  uint32_t frames = 0;
  bool hung = false;
  // Each variant loads the capture again, because variants change its data. The old copies leak.
  const auto begin_variant = [&] {
    log("repro: === variant %u/%u: '%s'", static_cast<unsigned>(variant + 1),
        static_cast<unsigned>(variants.size()), variants[variant].text.c_str());
    capture = Capture{};
    loaded = load_capture(capture);
    if (loaded) {
      change_data(capture, variants[variant]);
    }
    start = lastReport = OSGetTime();
    frames = 0;
  };
  begin_variant();
  while (WHBProcIsRunning()) {
    if (!hung && variant + 1 < variants.size() &&
        OSGetTime() - start > static_cast<OSTime>(OSSecondsToTicks(variants[variant].seconds))) {
      log("repro: variant '%s' passed: %u draws", variants[variant].text.c_str(), frames * variants[variant].reps);
      ++variant;
      begin_variant();
    }
    const Options& options = variants[variant];
    if (hung) {
      OSSleepTicks(OSMillisecondsToTicks(100));
      continue;
    }
    // The first frames log each step, so a hang that blocks inside a GX2 or WHB call still
    // shows where.
    const bool verbose = frames < 3;
    if (verbose) {
      log("repro: frame %u: begin", frames);
    }
    WHBGfxBeginRender();
    WHBGfxBeginRenderTV();
    WHBGfxClearColor(0.1f, 0.1f, 0.3f, 1.f);
    if (loaded) {
      draw_capture(capture, options);
    }
    if (verbose) {
      log("repro: frame %u: draws recorded", frames);
    }
    WHBGfxFinishRenderTV();
    WHBGfxBeginRenderDRC();
    WHBGfxClearColor(0.1f, 0.1f, 0.3f, 1.f);
    WHBGfxFinishRenderDRC();
    GX2Flush();
    if (verbose) {
      log("repro: frame %u: flushed, waiting for the GPU", frames);
    }
    if (!wait_gpu()) {
      log("repro: GPU HANG, variant '%s', frame %u (%u draws per frame); retired %llu of %llu", options.text.c_str(), frames,
          options.reps,
          GX2GetRetiredTimeStamp(), GX2GetLastSubmittedTimeStamp());
      hung = true;
      continue;
    }
    if (frames == 0 && loaded) {
      log("repro: the GPU finished frame 0; counting pixels");
      count_pixels();
    }
    WHBGfxFinishRender();
    if (verbose) {
      log("repro: frame %u: done", frames);
    }
    if (frames == 0 && loaded && !options.gameContext) {
      write_own_context();
    }
    ++frames;
    const OSTime now = OSGetTime();
    if (now - lastReport >= static_cast<OSTime>(OSSecondsToTicks(2))) {
      log("repro: %u frames, %u draws, no hang", frames, frames * options.reps);
      lastReport = now;
    }
  }
  log("repro: exiting after %u frames%s", frames, hung ? " (GPU hung)" : "");
  if (!hung) {
    WHBGfxShutdown();
  }
  WHBProcShutdown();
  return 0;
}
