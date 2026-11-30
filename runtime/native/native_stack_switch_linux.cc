#include "runtime/native/native_stack_internal.h"

// System V x86-64：r12 保留旧 SP，rbp 保留跨段的展开链；回调遵守同一 ABI。
asm(R"(
.text
.p2align 4
.globl vela_native_call_on_stack
.type vela_native_call_on_stack,@function
vela_native_call_on_stack:
.cfi_startproc
pushq %rbp
.cfi_def_cfa_offset 16
.cfi_offset %rbp,-16
movq %rsp,%rbp
.cfi_def_cfa_register %rbp
pushq %r12
.cfi_offset %r12,-24
movq %rsp,%r12
movq %rdi,%rax
movq %rsi,%rdi
movq %rdx,%rsp
callq *%rax
movq %r12,%rsp
popq %r12
popq %rbp
.cfi_def_cfa %rsp,8
retq
.cfi_endproc
.size vela_native_call_on_stack,.-vela_native_call_on_stack
)");
