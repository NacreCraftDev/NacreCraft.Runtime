// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

.intel_syntax noprefix
#include "unixasmmacros.inc"
#include "asmconstants.h"

        // When JIT_WriteBarrier is copied into an allocated page,
        // helpers use this global variable to jump to it. This variable is set in InitThreadManager.
        .global C_FUNC(JIT_WriteBarrier_Loc)
#ifdef TARGET_APPLE
        .zerofill __DATA,__common,C_FUNC(JIT_WriteBarrier_Loc),8,3
#else
        .data
    C_FUNC(JIT_WriteBarrier_Loc):
        .quad 0
        .text
#endif


// The following helper will access ("probe") a word on each page of the stack
// starting with the page right beneath rsp down to the one pointed to by r11.
// The procedure is needed to make sure that the "guard" page is pushed down below the allocated stack frame.
// The call to the helper will be emitted by JIT in the function prolog.
//
// Before probing it checks the thread's soft stack limit through JIT_StackLimitCheck.
// When the frame would cross that limit, the cold path captures the caller's context
// and dispatches the preallocated StackOverflowException, so the overflow is catchable.
//
// NOTE: On Linux we must advance the stack pointer as we probe - it is not allowed to access 65535 bytes below rsp.
// Since this helper will modify a value of rsp - it must establish the frame pointer.
//
// See also https://github.com/dotnet/runtime/issues/9899#issue-303331518 for more information.

#define PROBE_PAGE_SIZE 0x1000

LEAF_ENTRY JIT_StackProbe, _TEXT
        // On entry:
        //   r11 - points to the lowest address on the stack frame being allocated (i.e. [InitialSp - FrameSize])
        //   rsp - points to some byte on the last probed page
        // On exit:
        //   r11 - is preserved
        //
        // NOTE: this helper will probe at least one page below the one pointed by rsp.

        push_nonvol_reg rbp
        mov     rbp, rsp
        set_cfa_register rbp, 16

        // Fixed frame below rbp. CFA stays at rbp+16, so libunwind can unwind
        // from inside the C++ check call.
        sub     rsp, 0x160

        mov     [rbp - 0x08], rax
        mov     [rbp - 0x10], rcx
        mov     [rbp - 0x18], rdx
        mov     [rbp - 0x20], rsi
        mov     [rbp - 0x28], rdi
        mov     [rbp - 0x30], r8
        mov     [rbp - 0x38], r9
        mov     [rbp - 0x40], r10
        mov     [rbp - 0x48], r11

        movups  [rbp - 0x58], xmm0
        movups  [rbp - 0x68], xmm1
        movups  [rbp - 0x78], xmm2
        movups  [rbp - 0x88], xmm3
        movups  [rbp - 0x98], xmm4
        movups  [rbp - 0xA8], xmm5
        movups  [rbp - 0xB8], xmm6
        movups  [rbp - 0xC8], xmm7
        movups  [rbp - 0xD8], xmm8
        movups  [rbp - 0xE8], xmm9
        movups  [rbp - 0xF8], xmm10
        movups  [rbp - 0x108], xmm11
        movups  [rbp - 0x118], xmm12
        movups  [rbp - 0x128], xmm13
        movups  [rbp - 0x138], xmm14
        movups  [rbp - 0x148], xmm15

        and     rsp, -16
        mov     rdi, r11
        call    C_FUNC(JIT_StackLimitCheck)
        test    eax, eax
        jnz     LOCAL_LABEL(StackOverflow)

        mov     rax, [rbp - 0x08]
        mov     rcx, [rbp - 0x10]
        mov     rdx, [rbp - 0x18]
        mov     rsi, [rbp - 0x20]
        mov     rdi, [rbp - 0x28]
        mov     r8,  [rbp - 0x30]
        mov     r9,  [rbp - 0x38]
        mov     r10, [rbp - 0x40]
        mov     r11, [rbp - 0x48]

        movups  xmm0,  [rbp - 0x58]
        movups  xmm1,  [rbp - 0x68]
        movups  xmm2,  [rbp - 0x78]
        movups  xmm3,  [rbp - 0x88]
        movups  xmm4,  [rbp - 0x98]
        movups  xmm5,  [rbp - 0xA8]
        movups  xmm6,  [rbp - 0xB8]
        movups  xmm7,  [rbp - 0xC8]
        movups  xmm8,  [rbp - 0xD8]
        movups  xmm9,  [rbp - 0xE8]
        movups  xmm10, [rbp - 0xF8]
        movups  xmm11, [rbp - 0x108]
        movups  xmm12, [rbp - 0x118]
        movups  xmm13, [rbp - 0x128]
        movups  xmm14, [rbp - 0x138]
        movups  xmm15, [rbp - 0x148]

        mov     rsp, rbp
        and     rsp, -PROBE_PAGE_SIZE  // rsp points to the **lowest address** on the last probed page
                                       // This is done to make the following loop end condition simpler.

LOCAL_LABEL(ProbeLoop):
        sub     rsp, PROBE_PAGE_SIZE   // rsp points to the lowest address of the **next page** to probe
        test    dword ptr [rsp], eax   // rsp points to the lowest address on the **last probed** page
        cmp     rsp, r11
        jg      LOCAL_LABEL(ProbeLoop) // if (rsp > r11), then we need to probe at least one more page.

        RESET_FRAME_WITH_RBP
        ret

LOCAL_LABEL(StackOverflow):
        // The checked method's frame was never established. Capture a CONTEXT
        // for the cold path, attribute it to the caller's call site and
        // dispatch the preallocated StackOverflowException.
        and     rsp, -16
        sub     rsp, (SIZEOF__CONTEXT + 16)
        mov     rdi, rsp
        call    C_FUNC(RtlCaptureContext)

        // RtlCaptureContext records this helper's rbp, not the managed caller's.
        mov     rax, [rbp]
        mov     [rsp + OFFSETOF__CONTEXT__Rbp], rax

        mov     rdi, rsp
        mov     rsi, [rbp + 8]         // return address into the checked prologue
        lea     rdx, [rbp + 16]        // caller SP at the call site
        call    C_FUNC(JIT_StackOverflowDispatch)
        int     3

LEAF_END_MARKED JIT_StackProbe, _TEXT

LEAF_ENTRY JIT_ValidateIndirectCall, _TEXT
        ret
LEAF_END JIT_ValidateIndirectCall, _TEXT

LEAF_ENTRY JIT_DispatchIndirectCall, _TEXT
        movabs r10, 0xCDCDCDCDCDCDCDCD // The real helper clobbers these registers, so clobber them too in the fake helper
        movabs r11, 0xCDCDCDCDCDCDCDCD
        rex64 jmp rax
LEAF_END JIT_DispatchIndirectCall, _TEXT
