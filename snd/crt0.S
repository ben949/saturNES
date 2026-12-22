| 68000 start-up for the sound driver: vector table at 0, then main().
        .section .vectors,"ax"
        .long   0x00007FF0              | initial SSP (SND_STACK_TOP)
        .long   _start                  | initial PC
        .rept   62
        .long   _trap
        .endr
        .text
        .globl  _start
_start:
        move.w  #0x2700,%sr             | no interrupts
        lea     __bss_start,%a0
        lea     __bss_end,%a1
1:      cmp.l   %a1,%a0
        bcc.s   2f
        clr.w   (%a0)+
        bra.s   1b
2:      jsr     main
| any exception (bus/address error, illegal instruction): leave a mark
| for the diagnostics (stage 238) and stop
_trap:  move.w  #238,0x800C
1:      bra.s   1b
