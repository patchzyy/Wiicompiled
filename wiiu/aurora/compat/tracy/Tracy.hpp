#pragma once
// Tracy replacement for the Wii U build of Aurora: profiling compiled out. See ../README.md.

#define ZoneScoped
#define ZoneScopedN(name)
#define ZoneScopedC(color)
#define ZoneScopedNC(name, color)
#define ZoneScopedS(depth)
#define ZoneScopedNS(name, depth)
#define ZoneNamed(var, active)
#define ZoneNamedN(var, name, active)
#define ZoneText(text, size)
#define ZoneTextV(var, text, size)
#define ZoneName(text, size)
#define ZoneValue(value)
#define FrameMark
#define FrameMarkNamed(name)
#define FrameMarkStart(name)
#define FrameMarkEnd(name)
#define TracyPlot(name, value)
#define TracyPlotConfig(name, type, step, fill, color)
#define TracyMessage(text, size)
#define TracyMessageL(text)
#define TracyAlloc(ptr, size)
#define TracyFree(ptr)
#define TracyLockable(type, var) type var
#define LockableBase(type) type
#define TracyCZoneN(ctx, name, active)
#define TracyCZoneEnd(ctx)
