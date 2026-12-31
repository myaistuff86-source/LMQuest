// What the converting on the headset needs besides the player's disc (quest_convert.cpp).
    .section .rodata
    .macro whole name, file
    .global \name
    .global \name\()End
    .hidden \name
    .hidden \name\()End
    .balign 16
\name:
    .incbin "\file"
\name\()End:
    .byte 0
    .endm
    whole lqSymbols, "convert/symbols.txt"
    whole lqSplits, "convert/splits.txt"
    whole lqHooks, "convert/hooks.txt"
    whole lqModuleRt, "convert/module_rt.cpp"
    whole lqCtx, "src/recomp/ctx.h"
    whole lqAbi, "src/recomp/module_abi.h"
    .section .note.GNU-stack,"",%progbits
