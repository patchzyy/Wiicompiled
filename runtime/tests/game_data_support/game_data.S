// game data for the tests, laid out like GameObjects.cs writes it.
#if defined(__APPLE__)
#define SYMBOL(name) _##name
.section __TEXT,__const
#else
#define SYMBOL(name) name
#if defined(__ELF__)
.section .rodata,"a",@progbits
#else
.section .rdata,"dr"
#endif
#endif

.p2align 4
.globl SYMBOL(kGameData)
.globl SYMBOL(kGame)
SYMBOL(kGameData):
SYMBOL(kGame):
.incbin MKW_GAME_DATA

.p2align 4
.globl SYMBOL(kModData)
SYMBOL(kModData):
#if defined(MKW_MOD_DATA)
.incbin MKW_MOD_DATA
#else
.long 0
#endif

.globl SYMBOL(kMkwSetupVersion)
SYMBOL(kMkwSetupVersion):
.asciz MKW_SETUP_VERSION

#if defined(__ELF__)
.section .note.GNU-stack,"",@progbits
#endif
