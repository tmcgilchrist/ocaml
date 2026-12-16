/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*             Xavier Leroy, projet Cristal, INRIA Rocquencourt           */
/*                                                                        */
/*   Copyright 1996 Institut National de Recherche en Informatique et     */
/*     en Automatique.                                                    */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

/* Machine-dependent interface with the asm code */

#ifndef CAML_STACK_H
#define CAML_STACK_H

#ifdef CAML_INTERNALS

/* Macros to access OCaml stacks */

/* An OCaml stack is composed of one or several "chunks", each chunk
   being a sequence of frames (activation records) for ocamlopt-generated
   functions.

   A chunk terminates when the OCaml code calls into C code
   (explicitly or to perform garbage collection or signal polling).

   A chunk starts when the program starts, or a fiber is created,
   or a callback is performed from C to OCaml.

   If [sp] points to the bottom of an OCaml stack,
   [First_frame(sp)] is the first stack frame of the first chunk of this stack.

   If [sp] points to the special frame for [caml_start_program] or
   [caml_callback_*], this marks the end of the current chunk.
   The saved value of [gc_regs] for the previous chunk is in
   [Saved_gc_regs(sp)], and [Stack_header_size] bytes must be skipped
   to find the first frame of the next chunk, or to reach the top of the stack.
*/

#ifdef TARGET_power
/* Size of the gc_regs structure, in words.
   See power.S and power/proc.ml for the indices */
#ifdef WITH_FRAME_POINTERS
#define Wosize_gc_regs \
  (22 /* int regs, r23 is ALLOC_PTR */ + 14 /* caller-save float regs */)
#else
#define Wosize_gc_regs \
  (23 /* int regs, r23 is ALLOC_PTR, r31 allocatable */ \
   + 14 /* caller-save float regs */)
#endif
#define Saved_return_address_raw(sp) *((intnat *)((sp) + 16))
#define First_frame(sp) (sp)
/* Stack header layout: RESERVED_STACK (32) + TRAP_SIZE + gc_regs (16).
   TRAP_SIZE matches the value used in power.S and emit.mlp:
   48 with frame pointers, 16 otherwise. */
#ifdef WITH_FRAME_POINTERS
#define Saved_gc_regs(sp) (*(value **)((sp) + 32 + 48 + 8))
#define Stack_header_size (32 + 48 + 16)
#else
#define Saved_gc_regs(sp) (*(value **)((sp) + 32 + 16 + 8))
#define Stack_header_size (32 + 16 + 16)
#endif
#define CODE_POINTER_MARK_BIT 0
#endif

#ifdef TARGET_s390x
#define Wosize_gc_regs (2 + 9 /* int regs */ + 16 /* float regs */)
#define Saved_return_address_raw(sp) *((intnat *)((sp) - 8))
#define First_frame(sp) ((sp) + 8)
#define Saved_gc_regs(sp) (*(value **)((sp) + 24))
#define Stack_header_size 32
#endif

#ifdef TARGET_amd64
/* Size of the gc_regs structure, in words.
   See amd64.S and amd64/proc.ml for the indices */
#define Wosize_gc_regs (13 /* int regs */ + 16 /* float regs */)
#define Saved_return_address_raw(sp) *((intnat *)((sp) - 8))
#ifdef WITH_FRAME_POINTERS
#define First_frame(sp) ((sp) + 16)
#else
#define First_frame(sp) ((sp) + 8)
#endif
#define Saved_gc_regs(sp) (*(value **)((sp) + 24))
#define Stack_header_size 32
#endif

#ifdef TARGET_arm64
/* Size of the gc_regs structure, in words.
   See arm64.S and arm64/proc.ml for the indices */
#define Wosize_gc_regs (2 + 24 /* int regs */ + 24 /* float regs */)
#define Saved_return_address_raw(sp) *((intnat *)((sp) - 8))
#define First_frame(sp) ((sp) + 16)
#define Saved_gc_regs(sp) (*(value **)((sp) + 24))
#define Stack_header_size 32
#define CODE_POINTER_MARK_BIT 60
#endif

#ifdef TARGET_riscv
/* Size of the gc_regs structure, in words.
   See riscv.S and riscv/proc.ml for the indices */
#define Wosize_gc_regs (2 + 22 /* int regs */ + 20 /* float regs */)
#define Saved_return_address_raw(sp) *((intnat *)((sp) - 8))
#define First_frame(sp) ((sp) + 16)
#define Saved_gc_regs(sp) (*(value **)((sp) + 24))
#define Stack_header_size 32
#define CODE_POINTER_MARK_BIT 0
#endif

/* Note [Generational stack scanning]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   On targets that define CODE_POINTER_MARK_BIT (POWER, RISC-V and ARM64)
   the minor GC does not rescan stack frames it has already scanned. With
   SCANNING_ONLY_RECENT_FRAMES (see scan_stack_frames in fiber.c) it sets
   the mark bit in the saved return address of every frame it visits, and
   stops at the first frame whose saved return address already has the
   bit set. On amd64 and s390x every scan visits the whole stack.

   This is sound because a frame's slots are written only by its own
   function, and that function can only run again after the frames above
   it have been popped. It then reaches the GC only through a new call,
   which saves a new, unmarked return address. So a marked return address
   identifies a frame that has not run since an earlier minor GC scanned
   it, and the same holds for every frame below it. Those frames contain
   no young pointers: the earlier scan replaced them with the promoted
   copies.

   Scans that need every frame (major GC, compaction, heap verification)
   pass no flag, and scan_stack_frames masks the bit off. Every other
   reader of saved return addresses must also ignore the bit: use
   Saved_return_address, not Saved_return_address_raw. The hardware
   ignores it on return (RISC-V jalr clears bit 0, POWER blr ignores the
   low bits, ARM64 Linux ignores the top byte) or the code generator masks
   it before ret (ARM64 elsewhere, see asmcomp/arm64/emit.mlp).
*/
#ifdef CODE_POINTER_MARK_BIT
#define CODE_POINTER_MARK_MASK ((uintnat) 1 << CODE_POINTER_MARK_BIT)
#define Already_scanned(sp, retaddr) ((retaddr) & CODE_POINTER_MARK_MASK)
#define Mask_already_scanned(retaddr) ((retaddr) & ~CODE_POINTER_MARK_MASK)
#define Saved_return_address(sp) \
  Mask_already_scanned(Saved_return_address_raw(sp))
#define Mark_scanned(sp, retaddr) \
  Saved_return_address_raw(sp) = (retaddr) | CODE_POINTER_MARK_MASK
#else
#define Saved_return_address Saved_return_address_raw
#endif

/* Declaration of variables used in the asm code */
extern value * caml_globals[];
extern intnat caml_globals_inited;

#endif /* CAML_INTERNALS */

#endif /* CAML_STACK_H */
