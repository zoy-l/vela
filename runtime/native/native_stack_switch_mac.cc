#include "runtime/native/native_stack_internal.h"

// Darwin arm64：旧帧保持地址不变，x19 保留 SP，标准帧记录连接两段的展开链。
asm(R"(
.text
.p2align 2
.globl _vela_native_call_on_stack
_vela_native_call_on_stack:
.cfi_startproc
stp x29,x30,[sp,#-32]!
.cfi_def_cfa_offset 32
.cfi_offset w29,-32
.cfi_offset w30,-24
stp x19,x20,[sp,#16]
.cfi_offset w19,-16
.cfi_offset w20,-8
mov x29,sp
.cfi_def_cfa_register w29
mov x19,sp
mov x16,x0
mov x0,x1
mov sp,x2
blr x16
mov sp,x19
ldp x19,x20,[sp,#16]
ldp x29,x30,[sp],#32
.cfi_def_cfa wsp,0
ret
.cfi_endproc
)");
