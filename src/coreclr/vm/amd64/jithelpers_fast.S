// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

.intel_syntax noprefix
#include "unixasmmacros.inc"
#include "asmconstants.h"

// JIT_ByRefWriteBarrier has weird semantics, see usage in StubLinkerX86.cpp
//
// Entry:
//   RDI - address of ref-field (assigned to)
//   RSI - address of the data  (source)
//   RCX is trashed
//   RAX is trashed
//
//   NOTE: Keep in sync with RBM_CALLEE_TRASH_WRITEBARRIER_BYREF and RBM_CALLEE_GCTRASH_WRITEBARRIER_BYREF
//         if you add more trashed registers.
//
// Exit:
//   RDI, RSI are incremented by SIZEOF(LPVOID)
//
LEAF_ENTRY JIT_ByRefWriteBarrier, _TEXT
        mov     rcx, [rsi]

// If !WRITE_BARRIER_CHECK do the write first, otherwise we might have to do some ShadowGC stuff
#ifndef WRITE_BARRIER_CHECK
        // rcx is [rsi]
        mov     [rdi], rcx
#endif

        // When WRITE_BARRIER_CHECK is defined _NotInHeap will write the reference
        // but if it isn't then it will just return.
        //
        // See if this is in GCHeap
        cmp     rdi, [C_VAR(g_lowest_address)]
        jb      LOCAL_LABEL(NotInHeap_ByRefWriteBarrier)
        cmp     rdi, [C_VAR(g_highest_address)]
        jnb     LOCAL_LABEL(NotInHeap_ByRefWriteBarrier)

#ifdef WRITE_BARRIER_CHECK
        // we can only trash rcx in this function so in _DEBUG we need to save
        // some scratch registers.
        push    r10
        push    r11
        push    rax

        // **ALSO update the shadow GC heap if that is enabled**
        // Do not perform the work if g_GCShadow is 0
        cmp     qword ptr [C_VAR(g_GCShadow)], 0
        je      LOCAL_LABEL(NoShadow_ByRefWriteBarrier)

        // If we end up outside of the heap don't corrupt random memory
        mov     r10, rdi
        sub     r10, [C_VAR(g_lowest_address)]
        jb      LOCAL_LABEL(NoShadow_ByRefWriteBarrier)

        // Check that our adjusted destination is somewhere in the shadow gc
        add     r10, [C_VAR(g_GCShadow)]
        cmp     r10, [C_VAR(g_GCShadowEnd)]
        jnb     LOCAL_LABEL(NoShadow_ByRefWriteBarrier)

        // Write ref into real GC
        mov     [rdi], rcx
        // Write ref into shadow GC
        mov     [r10], rcx

        // Ensure that the write to the shadow heap occurs before the read from
        // the GC heap so that race conditions are caught by INVALIDGCVALUE
        mfence

        // Check that GC/ShadowGC values match
        mov     r11, [rdi]
        mov     rax, [r10]
        cmp     rax, r11
        je      LOCAL_LABEL(DoneShadow_ByRefWriteBarrier)
        movabs  r11, INVALIDGCVALUE
        mov     [r10], r11

        jmp     LOCAL_LABEL(DoneShadow_ByRefWriteBarrier)

    // If we don't have a shadow GC we won't have done the write yet
    LOCAL_LABEL(NoShadow_ByRefWriteBarrier):
        mov     [rdi], rcx

    // If we had a shadow GC then we already wrote to the real GC at the same time
    // as the shadow GC so we want to jump over the real write immediately above.
    // Additionally we know for sure that we are inside the heap and therefore don't
    // need to replicate the above checks.
    LOCAL_LABEL(DoneShadow_ByRefWriteBarrier):
        pop     rax
        pop     r11
        pop     r10
#endif

#ifdef FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP
        // Update the write watch table if necessary
        cmp     byte ptr [C_VAR(g_sw_ww_enabled_for_gc_heap)], 0x0
        je      LOCAL_LABEL(CheckCardTable_ByRefWriteBarrier)
        mov     rax, rdi
        shr     rax, 0xC // SoftwareWriteWatch::AddressToTableByteIndexShift
        add     rax, qword ptr [C_VAR(g_write_watch_table)]
        cmp     byte ptr [rax], 0x0
        jne     LOCAL_LABEL(CheckCardTable_ByRefWriteBarrier)
        mov     byte ptr [rax], 0xFF
#endif

        // See if we can just quick out
    LOCAL_LABEL(CheckCardTable_ByRefWriteBarrier):
        cmp     rcx, [C_VAR(g_ephemeral_low)]
        jb      LOCAL_LABEL(Exit_ByRefWriteBarrier)
        cmp     rcx, [C_VAR(g_ephemeral_high)]
        jnb     LOCAL_LABEL(Exit_ByRefWriteBarrier)

        mov     rax, rcx

        mov     cl, [C_VAR(g_region_shr)]
        test    cl, cl
        je      LOCAL_LABEL(SkipCheck_ByRefWriteBarrier)

        // check if the source is in gen 2 - then it's not an ephemeral pointer
        shr     rax, cl
        add     rax, [C_VAR(g_region_to_generation_table)]
        cmp     byte ptr [rax], 0x82
        je      LOCAL_LABEL(Exit_ByRefWriteBarrier)

        // check if the destination happens to be in gen 0
        mov     rax, rdi
        shr     rax, cl
        add     rax, [C_VAR(g_region_to_generation_table)]
        cmp     byte ptr [rax], 0
        je      LOCAL_LABEL(Exit_ByRefWriteBarrier)
    LOCAL_LABEL(SkipCheck_ByRefWriteBarrier):

        cmp     byte ptr [C_VAR(g_region_use_bitwise_write_barrier)], 0
        je      LOCAL_LABEL(CheckCardTableByte_ByRefWriteBarrier)

        // compute card table bit
        mov     rcx, rdi
        mov     al, 1
        shr     rcx, 8
        and     cl, 7
        shl     al, cl

        // move current rdi value into rcx and then increment the pointers
        mov     rcx, rdi
        add     rsi, 0x8
        add     rdi, 0x8

        // Check if we need to update the card table
        // Calc pCardByte
        shr     rcx, 0xB
        add     rcx, [C_VAR(g_card_table)]

        // Check if this card table bit is already set
        test    byte ptr [rcx], al
        je      LOCAL_LABEL(SetCardTableBit_ByRefWriteBarrier)
        REPRET

    LOCAL_LABEL(SetCardTableBit_ByRefWriteBarrier):
        lock or byte ptr [rcx], al
        jmp     LOCAL_LABEL(CheckCardBundle_ByRefWriteBarrier)
LOCAL_LABEL(CheckCardTableByte_ByRefWriteBarrier):

        // move current rdi value into rcx and then increment the pointers
        mov     rcx, rdi
        add     rsi, 0x8
        add     rdi, 0x8

        // Check if we need to update the card table
        // Calc pCardByte
        shr     rcx, 0xB
        add     rcx, [C_VAR(g_card_table)]

        // Check if this card is dirty
        cmp     byte ptr [rcx], 0xFF
        jne     LOCAL_LABEL(UpdateCardTable_ByRefWriteBarrier)
        REPRET

    LOCAL_LABEL(UpdateCardTable_ByRefWriteBarrier):
        mov     byte ptr [rcx], 0xFF

    LOCAL_LABEL(CheckCardBundle_ByRefWriteBarrier):

#ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
        // check if we need to update the card bundle table
        // restore destination address from rdi - rdi has been incremented by 8 already
        lea     rcx, [rdi-8]
        shr     rcx, 0x15
        add     rcx, [C_VAR(g_card_bundle_table)]
        cmp     byte ptr [rcx], 0xFF
        jne     LOCAL_LABEL(UpdateCardBundleTable_ByRefWriteBarrier)
        REPRET

    LOCAL_LABEL(UpdateCardBundleTable_ByRefWriteBarrier):
        mov     byte ptr [rcx], 0xFF
#endif
        ret

    .balign 16
    LOCAL_LABEL(NotInHeap_ByRefWriteBarrier):
// If WRITE_BARRIER_CHECK then we won't have already done the mov and should do it here
// If !WRITE_BARRIER_CHECK we want _NotInHeap and _Leave to be the same and have both
// 16 byte aligned.
#ifdef WRITE_BARRIER_CHECK
        // rcx is [rsi]
        mov     [rdi], rcx
#endif
    LOCAL_LABEL(Exit_ByRefWriteBarrier):
        // Increment the pointers before leaving
        add     rdi, 0x8
        add     rsi, 0x8
        ret
LEAF_END_MARKED JIT_ByRefWriteBarrier, _TEXT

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

// ------------------------------------------------------------------
// __declspec(naked) void F_CALL_CONV JIT_WriteBarrier_Callable(Object **dst, Object* val)
.balign 16
LEAF_ENTRY  JIT_WriteBarrier_Callable, _TEXT
    // JIT_WriteBarrier(Object** dst, Object* src)
    jmp     [rip + C_FUNC(JIT_WriteBarrier_Loc)]
LEAF_END JIT_WriteBarrier_Callable, _TEXT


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
