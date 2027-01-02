// the convention of every helper that generated code calls: sysv on x64, also on windows, and the normal one on arm64
#pragma once
#ifdef __x86_64__
#define FG_CALL __attribute__((sysv_abi))
#else
#define FG_CALL
#endif
#define FG extern "C" FG_CALL
