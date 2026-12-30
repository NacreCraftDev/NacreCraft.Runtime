; Licensed to the .NET Foundation under one or more agreements.
; The .NET Foundation licenses this file to you under the MIT license.

; ***********************************************************************
; File: JitHelpers_Fast.asm
;
; Notes: routinues which we believe to be on the hot path for managed
;        code in most scenarios.
; ***********************************************************************


include AsmMacros.inc
include asmconstants.inc

; Min amount of stack space that a nested function should allocate.
MIN_SIZE equ 28h

EXTERN  g_ephemeral_low:QWORD
EXTERN  g_ephemeral_high:QWORD
EXTERN  g_lowest_address:QWORD
EXTERN  g_highest_address:QWORD
EXTERN  g_card_table:QWORD
EXTERN  g_region_shr:BYTE
EXTERN  g_region_use_bitwise_write_barrier:BYTE
EXTERN  g_region_to_generation_table:QWORD
EXTERN  JIT_StackLimitCheck:PROC
EXTERN  JIT_StackOverflowDispatch:PROC
EXTERN  RtlCaptureContext:PROC

ifdef FEATURE_MANUALLY_MANAGED_CARD_BUNDLES
EXTERN g_card_bundle_table:QWORD
endif

ifdef FEATURE_USE_SOFTWARE_WRITE_WATCH_FOR_GC_HEAP
EXTERN  g_write_watch_table:QWORD
EXTERN  g_sw_ww_enabled_for_gc_heap:BYTE
endif

ifdef WRITE_BARRIER_CHECK
; Those global variables are always defined, but should be 0 for Server GC
g_GCShadow                      TEXTEQU <?g_GCShadow@@3PEAEEA>
g_GCShadowEnd                   TEXTEQU <?g_GCShadowEnd@@3PEAEEA>
EXTERN  g_GCShadow:QWORD
EXTERN  g_GCShadowEnd:QWORD
endif

INVALIDGCVALUE          equ     0CCCCCCCDh

ifdef _DEBUG
extern JIT_WriteBarrier_Debug:proc
endif


Section segment para 'DATA'

        align   16

        public  JIT_WriteBarrier_Loc
JIT_WriteBarrier_Loc:
        dq 0

; There is an even more optimized version of these helpers possible which takes
; advantage of knowledge of which way the ephemeral heap is growing to only do 1/2
; that check (this is more significant in the JIT_WriteBarrier case).
;
; Additionally we can look into providing helpers which will take the src/dest from
; specific registers (like x86) which _could_ (??) make for easier register allocation
; for the JIT64, however it might lead to having to have some nasty code that treats
; these guys really special like... :(.
;
; Version that does the move, checks whether or not it's in the GC and whether or not
; it needs to have it's card updated
;
; void JIT_CheckedWriteBarrier(Object** dst, Object* src)
LEAF_ENTRY JIT_CheckedWriteBarrier, _TEXT

        ; When WRITE_BARRIER_CHECK is defined _NotInHeap will write the reference
        ; but if it isn't then it will just return.
        ;
        ; See if this is in GCHeap
        cmp     rcx, [g_lowest_address]
        jb      NotInHeap
        cmp     rcx, [g_highest_address]
        jnb     NotInHeap

        jmp     QWORD PTR [JIT_WriteBarrier_Loc]

    NotInHeap:
        ; See comment above about possible AV
        mov     [rcx], rdx
        ret
LEAF_END_MARKED JIT_CheckedWriteBarrier, _TEXT

; The following helper will access ("probe") a word on each page of the stack
; starting with the page right beneath rsp down to the one pointed to by r11.
; The procedure is needed to make sure that the "guard" page is pushed down below the allocated stack frame.
; The call to the helper will be emitted by JIT in the function/funclet prolog when large (larger than 0x3000 bytes) stack frame is required.
;
; NOTE: this helper will not modify the value of rsp on exit.

PROBE_PAGE_SIZE equ 1000h

; The helper calls into the VM to check the thread's soft stack limit, so it
; needs a real frame with unwind information. Without it a GC that suspended
; the thread inside JIT_StackLimitCheck could not walk past this frame.
NESTED_ENTRY JIT_StackProbe, _TEXT
        ; On entry:
        ;   r11 - points to the lowest address on the stack frame being allocated (i.e. [InitialSp - FrameSize])
        ;   rsp - points to some byte on the last probed page
        ; On exit:
        ;   rax - is not preserved
        ;   r11 - is preserved
        ;
        ; Before probing, check the thread's soft stack limit. The limit is
        ; the stack allocation base plus the reserved zone; crossing it throws
        ; a managed StackOverflowException instead of letting the OS terminate
        ; the process.
        ; JIT_StackLimitCheck is a C++ function and follows the normal Windows
        ; x64 calling convention, so it clobbers all volatile registers and
        ; requires rsp to be 16-byte aligned at the call. Save the volatile
        ; registers here: the JIT assumes that the stack probe helper preserves
        ; every register except rax. In particular r10 (the secret stub
        ; parameter / generic context) and the volatile xmm registers must be
        ; preserved.
        push_vol_reg rcx
        push_vol_reg rdx
        push_vol_reg r8
        push_vol_reg r9
        push_vol_reg r10
        push_vol_reg r11
        END_PROLOGUE

        ; The stack pointer is not necessarily 16-byte aligned here: the number
        ; of callee-saved registers pushed by the caller's prologue varies. Save
        ; the current stack pointer, align down to 16 bytes and reserve a
        ; scratch area below the pushed registers.
        mov     rax, rsp
        and     rsp, -16
        sub     rsp, 256
        movaps  0[rsp], xmm0
        movaps  16[rsp], xmm1
        movaps  32[rsp], xmm2
        movaps  48[rsp], xmm3
        movaps  64[rsp], xmm4
        movaps  80[rsp], xmm5
        mov     [rsp+96], rax     ; rax points at the saved r11

        mov     rcx, [rax]        ; frameLow = lowest address of the frame being allocated
        call    JIT_StackLimitCheck
        test    eax, eax
        jnz     StackOverflow

        mov     rax, [rsp+96]
        movaps  xmm0, 0[rsp]
        movaps  xmm1, 16[rsp]
        movaps  xmm2, 32[rsp]
        movaps  xmm3, 48[rsp]
        movaps  xmm4, 64[rsp]
        movaps  xmm5, 80[rsp]
        mov     rsp, rax

        mov     r11, [rsp]        ; reload the frame low address saved above

        ; NOTE: this helper will probe at least one page below the one pointed by rsp.

        mov     rax, rsp               ; rax points to some byte on the last probed page
        and     rax, -PROBE_PAGE_SIZE  ; rax points to the **lowest address** on the last probed page
                                       ; This is done to make the following loop end condition simpler.

ProbeLoop:
        sub     rax, PROBE_PAGE_SIZE   ; rax points to the lowest address of the **next page** to probe
        test    dword ptr [rax], eax   ; rax points to the lowest address on the **last probed** page
        cmp     rax, r11
        jg      ProbeLoop              ; If (rax > r11), then we need to probe at least one more page.

        pop     r11
        pop     r10
        pop     r9
        pop     r8
        pop     rdx
        pop     rcx
        ret

StackOverflow:
        ; The frame would cross the soft limit. Capture the context here, where
        ; the nonvolatile registers still hold the checked method's caller values,
        ; then replace IP/SP with the caller's call site and let the VM unwind one
        ; frame and dispatch the preallocated StackOverflowException.
        mov     r10, [rsp+96]      ; stack pointer after the callee-saved pushes
        mov     rdx, [r10+48]      ; ip = return address in the checked method's prologue
        lea     r8,  [r10+56]      ; sp = stack pointer at the call site
        sub     rsp, 4E0h          ; CONTEXT (4D0h) plus ip/sp slots; keeps 16-byte alignment
        mov     [rsp+4D0h], rdx
        mov     [rsp+4D8h], r8
        mov     rcx, rsp
        call    RtlCaptureContext
        mov     rcx, rsp
        mov     rdx, [rsp+4D0h]
        mov     r8,  [rsp+4D8h]
        call    JIT_StackOverflowDispatch
        int     3

NESTED_END_MARKED JIT_StackProbe, _TEXT

LEAF_ENTRY JIT_ValidateIndirectCall, _TEXT
        ret
LEAF_END JIT_ValidateIndirectCall, _TEXT

LEAF_ENTRY JIT_DispatchIndirectCall, _TEXT
ifdef _DEBUG
        mov r10, 0CDCDCDCDCDCDCDCDh ; The real helper clobbers these registers, so clobber them too in the fake helper
        mov r11, 0CDCDCDCDCDCDCDCDh
endif
        rexw jmp rax
LEAF_END JIT_DispatchIndirectCall, _TEXT


        end
