    .section .start,"ax"
    .global _start
_start:
    tloadr r0, stack_top
    tmov sp, r0
    tjl probe_main
hang:
    tj hang
    .align 2
stack_top:
    .word 0x843000
