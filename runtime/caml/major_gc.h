/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*              Damien Doligez, projet Para, INRIA Rocquencourt           */
/*                                                                        */
/*   Copyright 1996 Institut National de Recherche en Informatique et     */
/*     en Automatique.                                                    */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

#ifndef CAML_MAJOR_GC_H
#define CAML_MAJOR_GC_H

#ifdef CAML_INTERNALS

#include <stdbool.h>

/* Note [Major GC phases and mark delay]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   A major cycle goes through four phases, recorded in caml_gc_phase. Each
   arrow is taken in a STW section, by the last domain to reach a barrier.
   For the last three, that domain first re-checks the condition (see Note
   [Termination detection] in major_gc.c).

     Phase_sweep_main            sweep only; allocate UNMARKED; no barrier
       |  marking requested; next minor GC runs caml_mark_roots_stw
     Phase_sweep_and_mark_main   sweep, mark, mark ephemerons
       |  all swept and marked, ephemeron round complete, no orphans
     Phase_mark_final            find dead Gc.finalise values, mark them
       |  final_update_first done, all marked, ephemerons done, no orphans
     Phase_sweep_ephe            sweep ephemerons, find Gc.finalise_last ones
       |  ephemerons swept, final_update_last done, no orphans
       v  end of cycle (stw_try_cycle_all_domains): back to Phase_sweep_main

   caml_gc_phase only changes while all domains are stopped, so a domain
   that runs between STW sections reads a stable value without
   synchronisation (with exceptions noted at caml_gc_phase in major_gc.c).

   Mark delay. A cycle does not start marking straight away. In
   Phase_sweep_main caml_marking_started() is false: new and promoted blocks
   are UNMARKED (caml_allocation_status), and the write barrier and the
   other darkening sites do nothing. When a domain has finished sweeping it
   enters an Idle sub-state (not a separate phase): its slices commit
   nominal work until work_counter reaches work_counter_min_before_mark (see
   Note [Major GC pacing] in major_gc.c), and then it calls
   request_mark_phase, which sets caml_gc_mark_phase_requested. Marking
   starts at the next STW minor collection. Its leader samples and clears
   the flag exactly once (caml_empty_minor_heap_setup), so that all domains
   agree, and after promotion every domain runs caml_mark_roots_stw, which
   switches to Phase_sweep_and_mark_main (see Note [Roots at the start of
   marking] in major_gc.c).

   UNMARKED allocation is safe before marking starts because the sweeper
   frees only GARBAGE, and because no root has been scanned yet: a block
   still reachable when marking starts is reached from the roots and marked.
   It is also useful: a block allocated or promoted in the sweep-only window
   that dies before marking starts is freed at the end of this cycle,
   instead of floating, MARKED, until the end of the next one (#13580).
   Once marking has started, new blocks must be MARKED: the roots have been
   scanned, and a new block may be reachable only from roots or blocks that
   the marker has already visited.

   (W1) A domain created in Phase_sweep_main allocates UNMARKED, so it must
        take part in marking: caml_init_major_gc increments
        num_domains_to_mark for it. A domain created after marking has
        started allocates MARKED and starts with marking_done set.
   (W2) Code that must finish marking or a cycle (empty_mark_stack,
        stw_finish_major_cycle) first forces marking to start, by calling
        request_mark_phase and then emptying the minor heaps.
   (W3) Marking can only start while every minor heap is empty, which is why
        caml_request_major_slice asks for a minor collection whenever the
        mark phase has been requested.
*/

typedef enum {
  Phase_sweep_main,
  Phase_sweep_and_mark_main,
  /* Sweeping and marking takes place, including ephemeron marking. */

  Phase_mark_final,
  /* Values with "first finalisers" (registered by Gc.finalise) are
   * identified to be run, marking their values. This may cause
   * further marking, and ephemeron marking. */

  Phase_sweep_ephe
  /* All marking has been finished. Ephemerons are swept and "last
   * finalisers" (Gc.finalise_last) are identified to be run. */
} gc_phase_t;

extern gc_phase_t caml_gc_phase;

Caml_inline int caml_marking_started(void)
{
  return caml_gc_phase != Phase_sweep_main;
}

Caml_inline bool caml_ephe_marking_ongoing(void)
{
  return
    caml_marking_started()
    && caml_gc_phase != Phase_sweep_ephe;
}

extern atomic_uintnat caml_gc_mark_phase_requested;
intnat caml_opportunistic_major_work_available (caml_domain_state*);
void caml_opportunistic_major_collection_slice (intnat);
/* auto-triggered slice from within the GC */
#define AUTO_TRIGGERED_MAJOR_SLICE -1
/* external triggered slice, but GC will compute the amount of work */
#define GC_CALCULATE_MAJOR_SLICE 0
void caml_major_collection_slice (intnat);
void caml_finish_sweeping(void);
void caml_finish_marking (void);
int caml_init_major_gc(caml_domain_state*);
void caml_teardown_major_gc(void);
void caml_darken(void*, value, volatile value* ignored);
void caml_darken_cont(value);
void caml_mark_root(value, value*);
void caml_mark_roots_stw(int, caml_domain_state **);
void caml_finish_major_cycle(int force_compaction);
void caml_init_major_pacing (void);
/* Reset any internal accounting the GC uses to set collection pacing.
 * For use at times when we have disturbed the usual pacing, for
 * example, after any synchronous major collection.
 */
void caml_reset_major_pacing(bool add_overhead);
#ifdef DEBUG
int caml_mark_stack_is_empty(void);
#endif
void caml_orphan_ephemerons(caml_domain_state*);
void caml_orphan_finalisers(caml_domain_state*);

/* This variable is only written with the world stopped,
   so it need not be atomic */
extern uintnat caml_major_cycles_completed;

Caml_inline void caml_update_major_allocated_words(
  caml_domain_state *self, intnat words, int direct
) {
  self->allocated_words += words;
  if (direct) {
    self->allocated_words_direct += words;
  }
  if (self->gc_policy & CAML_GC_RAMP_UP) {
    self->allocated_words_suspended += words;
  }
}

#endif /* CAML_INTERNALS */

#endif /* CAML_MAJOR_GC_H */
