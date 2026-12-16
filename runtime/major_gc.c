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

#define CAML_INTERNALS

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>

#include "caml/addrmap.h"
#include "caml/camlatomic.h"
#include "caml/config.h"
#include "caml/codefrag.h"
#include "caml/domain.h"
#include "caml/runtime_events.h"
#include "caml/fail.h"
#include "caml/fiber.h"
#include "caml/finalise.h"
#include "caml/globroots.h"
#include "caml/gc_stats.h"
#include "caml/memory.h"
#include "caml/memprof.h"
#include "caml/mlvalues.h"
#include "caml/platform.h"
#include "caml/roots.h"
#include "caml/signals.h"
#include "caml/shared_heap.h"
#include "caml/startup_aux.h"
#include "caml/weak.h"

/* Note [Major GC overview]
   ~~~~~~~~~~~~~~~~~~~~~~~~
   The major heap is collected by a mostly-concurrent, non-moving,
   incremental mark-and-sweep collector. The design is the one described in
   "Retrofitting Parallelism onto OCaml" (ICFP 2020), whose colour scheme
   comes from the VCGC collector. The GC design document (chapter "The
   major collector") gives a longer account, including how the code has
   moved on from the paper.

   - Each domain does GC work in slices, between runs of its own mutator.
     Slices need no synchronisation with other domains. Stop-the-world (STW)
     sections are used only to start marking (inside a minor collection), to
     change phase, and to end the cycle.
   - A block is UNMARKED, MARKED or GARBAGE (or NOT_MARKABLE). Marking turns
     UNMARKED into MARKED; sweeping turns GARBAGE into free space. The two
     sets are disjoint, so marking and sweeping overlap without locking, and
     at the end of a cycle the colours are relabelled in O(1). Marking is
     idempotent: two domains may mark the same block. Sweeping is disjoint:
     each domain sweeps only its own pools.
   - Marking is snapshot-at-the-beginning. Roots are darkened when marking
     starts, with every minor heap empty; the deletion barrier in caml_modify
     darkens overwritten values; blocks allocated after marking has started
     are MARKED. The marking work of a cycle is therefore bounded, which is
     what makes termination detection possible.
   - There is no grey colour: the grey set is the union of the domains' mark
     stacks.
   - A cycle starts sweep-only, and marking starts later, so that blocks that
     die early in the cycle are collected at its end.
   - The amount of work each slice does comes from global pacing counters.

   The Notes on the memory manager:

   Domains and stop-the-world sections
   - Note [Stop-the-world sections] (domain.c)
   - Note [Backup threads] (domain.c)
   - Note [Domain termination] (domain.c)
   - Note [minor heap layout] (domain.c)
   Allocation, polling, write barrier and memory model
   - Note [Allocation triggers and young_limit] (caml/domain_state.tbl)
   - Note [Polling and safepoints] (asmcomp/polling.ml)
   - Note [Write barrier] (memory.c)
   - Note [MM] (memory.c): enforcing the memory model
   - Note [MMPS] (memory.c): publication safety
   - Note [MMMOC] (memory.c): mixing the OCaml and C memory models
   Minor collection
   - Note [Minor GC overview] (minor_gc.c)
   - Note [Promotion protocol] (minor_gc.c)
   - Note [Pointers between minor heaps] (minor_gc.c)
   Major heap
   - Note [Pools and free runs] (shared_heap.c)
   - Note [Pool lists and sweeping] (shared_heap.c)
   - Note [Orphaned pools] (shared_heap.c)
   - Note [Compaction] (shared_heap.c)
   Major collection
   - Note [Colours and colour rotation] (major_gc.c)
   - Note [Major GC phases and mark delay] (caml/major_gc.h)
   - Note [Termination detection] (major_gc.c)
   - Note [Major GC pacing] (major_gc.c)
   - Note [Mark stack] (major_gc.c)
   - Note [Marking lazy values] (major_gc.c)
   - Note [Roots at the start of marking] (major_gc.c)
   - Note [Ending a major cycle] (major_gc.c)
   - Note [Orphaned work never outlives a cycle] (major_gc.c)
   - Note [Why Gc.full_major runs three cycles] (gc_ctrl.c)
   Fibers, ephemerons, finalisers and statmemprof
   - Note [Continuation marking] (fiber.c)
   - Note [Fiber stack lifetime] (fiber.c)
   - Note [Generational stack scanning] (caml/stack.h)
   - Note [Ephemeron marking rounds] (caml/weak.h)
   - Note [Ephemerons and the mutator] (weak.c)
   - Note [Ephemerons at minor GC] (weak.c)
   - Note [Finalisers and GC phases] (finalise.c)
   - Note [Memprof tracked blocks are weak] (memprof.c)
*/

/* Default speed setting for the major GC. */
_Atomic uintnat caml_percent_free = Percent_free_def;
_Atomic uintnat caml_small_heap_limit = Small_heap_limit_def;

/* The mark stack will be pruned if it grows bigger than
   1/caml_mark_stack_prune_factor of the domain's major heap size */
atomic_uintnat caml_mark_stack_prune_factor = 32;

/* This variable is only written with the world stopped, so it need not be
   atomic */
uintnat caml_major_cycles_completed = 0;

/* Note [Termination detection]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   Each phase ends when a conjunction of global counters reaches its target
   (is_complete_phase_* below):

     counter                              initialised             target
     num_domains_to_sweep                 #domains, cycle start   0
     num_domains_to_mark                  #domains, cycle start   0
     ephe_round_info.num_domains_done     0, marking start        num_todo
     num_domains_to_final_update_first    #domains, cycle start   0
     num_domains_to_final_update_last     #domains, cycle start   0
     num_domains_to_ephe_sweep            #domains, sweep_ephe    0
     num_domains_orphaning_finalisers     0                       0
     orphaned ephemerons and finalisers   -                       none

   (num_todo is ephe_round_info.num_domains_todo.) The counters count
   domains, not objects. A domain decrements a counter once, when its own
   share of the work is done, and remembers that in a per-domain flag
   (sweeping_done, marking_done, final_info->updated_first, ...).

   num_domains_to_sweep and num_domains_to_ephe_sweep only decrease. The
   others can go back up:
   - caml_darken increments num_domains_to_mark, and clears marking_done,
     when a domain that had finished marking darkens an UNMARKED block. This
     happens through the write barrier (caml_modify, caml_array_fill),
     ephemeron reads and blits (weak.c), ephemeron data marking (ephe_mark),
     Gc.finalise values found in Phase_mark_final (finalise.c), and the
     stack scan of a continuation (caml_darken_cont).
   - caml_init_major_gc increments num_domains_to_mark for a domain created
     in Phase_sweep_main, and both final-update counters for every new
     domain.
   - adopt_orphaned_work re-increments the final-update counters of an
     adopter that had already done its updates.
   Within Phase_sweep_and_mark_main num_domains_to_mark goes up and down
   freely, and even after it has reached 0 an ephemeron key or a Gc.finalise
   value can be resurrected and raise it again.

   So a domain that sees a complete phase outside a STW section has only a
   hint. It requests a STW section (stw_try_complete_gc_phase or
   stw_try_cycle_all_domains); there, the last domain to reach a barrier
   re-evaluates the predicate while all other domains are stopped at the
   barrier, so no new work can appear, and every domain acts on that one
   verdict. Without the re-check, work revived between the slice and the
   STW section would be lost and live blocks freed. Without the barrier,
   domains could reach different verdicts and some would end the cycle while
   others did not (see the comment in stw_try_cycle_all_domains).

   (W1) In mark(), the last domain to finish marking starts a new ephemeron
        round before it decrements num_domains_to_mark. In the other order,
        another domain could see "all marked, all domains done with the
        round" for a round that started before the last marking, and end the
        phase too early. See Note [Ephemeron marking rounds] in weak.h.
   (W2) stw_try_complete_gc_phase makes at most one transition (if / else
        if), so going from Phase_sweep_and_mark_main to Phase_sweep_ephe
        takes two STW sections.
   (W3) num_domains_to_mark means nothing before marking starts: in
        Phase_sweep_main nobody marks, so nobody decrements it.
   (W4) is_complete_phase_sweep_ephe does not test num_domains_to_mark.
        Once marking is over, ephemeron accessors clear dead keys before
        reading them, so the mutator cannot reach, and darken, an UNMARKED
        block (see Note [Ephemerons and the mutator] in weak.c). The end of
        the cycle asserts that num_domains_to_mark is still 0.

   The paper (Fig. 3 and Fig. 7) has one counter of domains to mark, one
   synchronisation per cycle, and re-checks the condition in a barrier only
   for MARK -> SWEEP_EPHE. The code adds a sweep counter, more phases and
   counters, and the barrier re-check for every transition, including the
   end of the cycle (#14813).
*/

/* [num_domains_to_sweep] records the number of domains to sweep in the current
   major cycle. The number is set to the [num_domains_in_stw] at the start of
   the cycle and _strictly decreases_ to 0.

   Domains created in a given cycle will not have any sweep work in that cycle.
   Sweep turns GARBAGE objects in the domain's own pools into free blocks
   (header POOL_FREE_HEADER: colour NOT_MARKABLE, tag No_scan_tag) and adds
   them to the free list. A new domain starts with no pools, and allocates
   UNMARKED or MARKED blocks, never GARBAGE ones, so it has nothing to sweep
   and is not counted in
   [num_domains_to_sweep].

   Terminating domains terminate after sweeping is complete for their domain.
   */
static atomic_uintnat num_domains_to_sweep;

/* [num_domains_to_mark] records the number of domains to mark in the current
   major cycle. The number is set to the [num_domains_in_stw] at the start of
   the cycle. The value of [num_domains_to_mark] may decrease or increase.

   [num_domains_to_mark] may grow larger than the value of [num_domains_in_stw]
   at the start of the cycle. This is because [caml_modify] may push a block
   into a potentially empty mark stack of the newly spawned domain.

   Terminating domains empty their mark stack before terminating. */
static atomic_uintnat num_domains_to_mark;

/* [num_domains_to_ephe_sweep] is set to the [participating_count] at the start
   of the [Phase_sweep_ephe] and strictly decreases. */
static atomic_uintnat num_domains_to_ephe_sweep;

/* [num_domains_to_final_update_first] and [num_domains_to_final_update_last]
   are initialised to [num_domains_in_stw] at the start of the cycle. Whenever
   a domain finishes processing its first or last finalisers, it decrements the
   appropriate counter.

   Newly created domains increment both counters. A terminating domain
   orphans its finalisers and then decrements the counters. The counters
   also increase when some orphaned finalisers are adopted by a terminating
   domain that had orphaned its finalisers. See [caml_final_domain_terminate]
   and [adopt_orphaned_work]. */
static atomic_uintnat num_domains_to_final_update_first;
static atomic_uintnat num_domains_to_final_update_last;

/* When domains terminate, they will orphan their finalisers. As mentioned in
   the comment attached to [num_domains_to_final_update_*] counters, a domain
   will decrement the counters when the corresponding finalisers are processed
   for that domain. We would like to preserve this invariant when adopting
   orphaned finalisers. To this end, we orphan and adopt finalisers only in
   [Phase_sweep_main] or [Phase_sweep_and_mark_main] when
   [num_domains_to_final_update_*] counters have not been decremented
   for the domain yet.

   [num_domains_orphaning_finalisers] keeps a count of the number of domains
   currently orphaning finalisers. This counter is only used in the
   [Phase_sweep_and_mark_main] to determine whether to proceed to
   [Phase_mark_final]. If domains are currently orphaning finalisers, we remain
   in [Phase_sweep_and_mark_main] so that the orphaned finalisers can be
   adopted before moving onto [Phase_mark_final] where the [GC.finalise]
   (finalise first) finalisers are processed. */
static atomic_uintnat num_domains_orphaning_finalisers = 0;

gc_phase_t caml_gc_phase;

/* The caml_gc_phase global is only ever updated at the end of the STW
   section, by the last domain leaving a barrier. This means that no
   synchronization is required on most accesses.

   We know of two situations in the runtime that could run in parallel
   with a phase update, and cannot safely access the gc phase:

   - The caml_domain_terminate logic runs after the thread has un-registered
     itself as a STW participant, so it may race with a STW section.

   - Opportunistic collections may happen while a domain is waiting on
     a STW barrier, so it might race with the code running inside
     another in-STW barrier. (It is possible that a deeper analysis of
     the current runtime code would in fact rule out such a race, but
     it is simpler to avoid phase accesses during opportunistic
     collections.)
   See Note [Major GC phases and mark delay] in major_gc.h.
 */

Caml_inline char caml_gc_phase_char(int may_access_gc_phase) {
  if (!may_access_gc_phase)
    return 'U';
  switch (caml_gc_phase) {
    case Phase_sweep_main:
      return 'S';
    case Phase_sweep_and_mark_main:
      return 'M';
    case Phase_mark_final:
      return 'F';
    case Phase_sweep_ephe:
      return 'E';
    default:
      return 'U';
  }
}

static bool is_complete_phase_sweep_and_mark_main (void);
static bool is_complete_phase_mark_final (void);
static bool is_complete_phase_sweep_ephe (void);

static bool is_complete_last_phase (void) {
  return is_complete_phase_sweep_ephe();
}

/*******************************************************************************
 * Prefetching
 ******************************************************************************/

#define PREFETCH_BUFFER_SIZE  (1 << 8)
#define PREFETCH_BUFFER_MIN   64 /* keep pb at least this full */
#define PREFETCH_BUFFER_MASK  (PREFETCH_BUFFER_SIZE - 1)

typedef struct prefetch_buffer {
  uintnat enqueued;
  uintnat dequeued;
  uintnat waterline;
  value   buffer[PREFETCH_BUFFER_SIZE];
} prefetch_buffer_t;

Caml_inline bool pb_full(const prefetch_buffer_t *pb)
{
  return pb->enqueued == (pb->dequeued + PREFETCH_BUFFER_SIZE);
}

Caml_inline uintnat pb_size(const prefetch_buffer_t *pb)
{
  return pb->enqueued - pb->dequeued;
}

Caml_inline bool pb_above_waterline(const prefetch_buffer_t *pb)
{
  return ((pb->enqueued - pb->dequeued) > pb->waterline);
}

Caml_inline void pb_drain_mode(prefetch_buffer_t *pb)
{
  pb->waterline = 0;
}

Caml_inline void pb_fill_mode(prefetch_buffer_t *pb)
{
  pb->waterline = PREFETCH_BUFFER_MIN;
}

Caml_inline void pb_push(prefetch_buffer_t* pb, value v)
{
  CAMLassert(Is_block(v));
  CAMLassert(!Is_young(v));
  CAMLassert(v != Debug_free_major);
  CAMLassert(pb->enqueued < pb->dequeued + PREFETCH_BUFFER_SIZE);

  pb->buffer[pb->enqueued & PREFETCH_BUFFER_MASK] = v;
  pb->enqueued += 1;
}

Caml_inline value pb_pop(prefetch_buffer_t *pb)
{
  CAMLassert(pb->enqueued > pb->dequeued);

  value v = pb->buffer[pb->dequeued & PREFETCH_BUFFER_MASK];
  pb->dequeued += 1;
  return v;
}

Caml_inline void prefetch_block(value v)
{
  /* Prefetch a block so that scanning it later avoids cache misses.
     We will access at least the header, but we don't yet know how
     many of the fields we will access - the block might be already
     marked, not scannable, or very short. The compromise here is to
     prefetch the header and the first few fields.

     We issue two prefetches, with the second being a few words ahead
     of the first. Most of the time, these will land in the same
     cacheline, be coalesced by hardware, and so not cost any more
     than a single prefetch. Two memory operations are issued only
     when the two prefetches land in different cachelines.

     In the case where the block is not already in cache, and yet is
     already marked, not markable, or extremely short, then we waste
     somewhere between 1/8-1/2 of a prefetch operation (in expectation,
     depending on alignment, word size, and cache line size), which is
     cheap enough to make this worthwhile.

     The prefetches are prefetchr (read), not prefetchw (write). The
     major GC often writes mark bits but is readonly if no marking
     need be done (because a block is already marked, or statically
     allocated). In such cases, a prefetchw causes contention. */
  caml_prefetchr((const void *)Hp_val(v));
  caml_prefetchr((const void *)&Field(v, 3));
}

/*******************************************************************************
 * Handling work counters
 ******************************************************************************/

static uintnat mark_work_done_between_slices(void)
{
  uintnat work = Caml_state->mark_work_done_between_slices;
  Caml_state->mark_work_done_between_slices = 0;
  return work;
}

static uintnat sweep_work_done_between_slices(void)
{
  uintnat work = Caml_state->sweep_work_done_between_slices;
  Caml_state->sweep_work_done_between_slices = 0;
  return work;
}

/*******************************************************************************
 * Ephemerons
 ******************************************************************************/

/* Ephemerons are a generalization of weak pointers. See
 * weak.[ch]. This is a potted summary of ephemeron semantics:
 *
 *     Each ephemeron is a block, and has a number of keys and a
 *     single data value, all of which may be blocks.  An ephemeron
 *     does not keep its keys alive. An ephemeron keeps its data value
 *     alive iff the ephemeron itself, and _all_ of its keys, are
 *     alive.
 *
 * Each domain maintains two linked lists, "todo" and "live", which
 * together include all ephemerons created by that domain (or adopted
 * from another domain which has since terminated). New ephemerons are
 * created on a domain's "live" list. At the start of marking, the
 * domain moves its "live" list to its "todo" list.
 *
 * During marking, a domain may scan its "todo list" in order to mark
 * each ephemeron's data value if the ephemeron and all of its keys
 * are marked. This scanning process is called "ephemeron marking"
 * (although in fact the marking it does is of the _data values_ of
 * the ephemerons). If an ephemeron's data value is marked in this
 * process, the ephemeron is moved to the "live" list.
 *
 * If this "ephemeron marking" does mark a data value block, that
 * block may itself be an ephemeron or an ephemeron key, or cause
 * further marking including an ephemeron or key. So that may change
 * the fate of an ephemeron (whether its data value survives),
 * including one which has previously been examined during ephemeron
 * marking by this or another domain. Thus, whichever domain owns
 * _that_ ephemeron must scan its "todo" list again.
 *
 * For this reason, ephemeron marking in each major GC cycle proceeds
 * in a number of "rounds". A new round is begun when the last domain
 * with marking work empties its mark stack. Ephemeron marking for a
 * major GC cycle can
 * only be concluded when every domain with ephemerons to mark reaches
 * the end of ephemeron marking _for the same round_, without newly
 * marking anything on that round.
 *
 * This process necessarily terminates as (a) it can only change
 * blocks from unmarked to marked, (b) the heap is finite, and (c) a
 * new round is only begun by marking at least one block. In practice
 * it terminates very quickly.
 *
 * Whenever a domain starts ephemeron marking, it starts in "the
 * current round" - the round most recently begun by any domain
 * emptying its mark stack. If all a domain's ephemeron's data values
 * survive, so its "todo" list is empty, it doesn't need to do any more
 * ephemeron marking on any round.
 *
 * Ephemeron marking is incremental, concurrent, and parallel. Each
 * domain has a "cursor" to record its current position on its own
 * "todo" list.
 *
 * After ephemeron marking is complete, all marking for this major GC
 * cycle is complete: the fate of all blocks on the heap has been
 * determined. Then, in `Phase_sweep_ephe`, each domain performs
 * "ephemeron sweeping" by iterating through all its ephemerons
 * again. Any ephemeron block which is not marked is discarded; all
 * surviving ephemerons are cleaned (removing keys which are not
 * marked, and data values if they have any unmarked keys). Ephemeron
 * sweeping cannot mark blocks so does not need to take place in
 * rounds.
 *
 * Remark: if the data of ephemeron A is found to be alive before the
 * data of ephemeron B in the current major GC cycle, then A will
 * occur before B in the todo list for the next cycle. In other words,
 * ephemerons dynamically get sorted in dependency order, which
 * reduces the number of rounds necessary.
 * In the details, this dependency order is preserved because
 * `ephe_mark()` pushes the element of `todo` into `live`, which
 * reverses their order, but then `ephe_sweep()` moves `live` into
 * `todo` and pushes them into `live` again, which reverses their
 * order a second time.
*/

extern value caml_ephe_none; /* See weak.c */

static struct {
  atomic_uintnat num_domains_todo;
  /* Number of domains that have a non-empty todo list for ephemeron marking.
   * (unspecified outside the marking phase) */

  atomic_uintnat round;
  /* Current ephemeron round number */

  atomic_uintnat num_domains_done;
  /* Number of domains that have a non-empty todo list for ephemeron marking,
   * but have completed the current ephemeron marking round.
   * See [has_completed_last_ephe_round]. */

} ephe_round_info;
/* In the first major cycle, there is no ephemeron marking to be done. */

/* ephe_round_info is always updated with the critical section protected by
 * ephe_lock or in the global barrier. However, the fields may be read without
 * the lock. */
static caml_plat_mutex ephe_lock = CAML_PLAT_MUTEX_INITIALIZER;

/* Global (not per-domain) preparation work for ephemeron marking. */
static void global_prepare_for_ephe_marking (int num_domains_in_stw) {
  caml_atomic_counter_init(&ephe_round_info.num_domains_done, 0);
  caml_atomic_counter_init(&ephe_round_info.num_domains_todo,
                           num_domains_in_stw);
  caml_atomic_counter_init(&ephe_round_info.round, 1);
}

/* Prepare to mark ephemerons by making all 'live' ephes become 'todo' */
static void prepare_for_ephe_marking(caml_domain_state *domain)
{
  CAMLassert(domain->ephe_info->todo == (value) NULL);
  domain->ephe_info->todo = domain->ephe_info->live;
  domain->ephe_info->live = (value) NULL;
  domain->ephe_info->round = 0;
  domain->ephe_info->cursor.todop = NULL;
  domain->ephe_info->cursor.round = 0;

  if (!domain->ephe_info->todo) {
    caml_atomic_counter_decr(&ephe_round_info.num_domains_todo);
    CAMLassert(caml_atomic_counter_value(&ephe_round_info.num_domains_done) <=
               caml_atomic_counter_value(&ephe_round_info.num_domains_todo));
  }
}

/* Ownership of [ephe_lock] is required to call this function. */
static bool has_completed_last_ephe_round (caml_domain_state *domain_state)
{
  return (domain_state->ephe_info->round == ephe_round_info.round);
}

/* Move to the next global ephemeron round. Called when all domains
 * are done marking. */
static void ephe_next_round (void)
{
  caml_plat_lock_blocking(&ephe_lock);

  CAMLassert(caml_atomic_counter_value(&ephe_round_info.num_domains_done) <=
             caml_atomic_counter_value(&ephe_round_info.num_domains_todo));
  caml_atomic_counter_init(&ephe_round_info.num_domains_done, 0);
  (void)caml_atomic_counter_incr(&ephe_round_info.round);

  caml_plat_unlock(&ephe_lock);
}

/* Record that a domain's "todo" list has been empty during the
 * current major cycle. */

static void ephe_todo_list_emptied (caml_domain_state *domain_state)
{
  /* This function is intended to be used during ephemeron marking,
     not ephemeron sweeping. */
  CAMLassert (caml_ephe_marking_ongoing());

  caml_plat_lock_blocking(&ephe_lock);
  if (has_completed_last_ephe_round(domain_state)) {
    /* Undo the increment to [num_domains_done] */
    (void)caml_atomic_counter_decr(&ephe_round_info.num_domains_done);
  }
  (void)caml_atomic_counter_decr(&ephe_round_info.num_domains_todo);
  CAMLassert(caml_atomic_counter_value(&ephe_round_info.num_domains_done) <=
             caml_atomic_counter_value(&ephe_round_info.num_domains_todo));
  caml_plat_unlock(&ephe_lock);
}

/* Record that a domain finished ephemeron marking for the given
 * ephemeron round, without adding anything to its mark stack. */

static void record_ephe_marking_done (
  caml_domain_state *domain_state, uintnat round)
{
  CAMLassert (round <=
              caml_atomic_counter_value(&ephe_round_info.round));
  CAMLassert (domain_state->marking_done);

  if (round < caml_atomic_counter_value(&ephe_round_info.round)) {
    /* The world has already moved on to some other round */
    return;
  }

  /* Domain has finished marking ephemerons for the current round */
  caml_plat_lock_blocking(&ephe_lock);
  if (round == caml_atomic_counter_value(&ephe_round_info.round)) {
    /* Round hasn't just advanced. */
    domain_state->ephe_info->round = round;
    if (domain_state->ephe_info->todo) {
      (void)caml_atomic_counter_incr(&ephe_round_info.num_domains_done);
      CAMLassert(caml_atomic_counter_value(&ephe_round_info.num_domains_done) <=
                 caml_atomic_counter_value(&ephe_round_info.num_domains_todo));
    }
  }
  caml_plat_unlock(&ephe_lock);
}

/* Global (not per-domain) preparation work for ephemeron sweeping. */
static void global_prepare_for_ephe_sweeping (int participant_count)
{
  caml_atomic_counter_init(&num_domains_to_ephe_sweep, participant_count);
}

/* Prepare to sweep ephemerons by moving the ephemerons on the live
   list to the todo list. This is needed since the live list may
   contain ephemerons with unmarked keys, which need to be
   cleaned. */
static void prepare_for_ephe_sweeping (caml_domain_state *domain_state)
{
  domain_state->ephe_info->todo =
    caml_ephe_list_append(
      domain_state->ephe_info->todo,
      domain_state->ephe_info->live);
  domain_state->ephe_info->live = 0;

  /* If the todo list is empty, then the ephemeron has no sweeping work
   * to do. */
  if (domain_state->ephe_info->todo == 0) {
    (void)caml_atomic_counter_decr(&num_domains_to_ephe_sweep);
  }
}

enum mark_flag { MARK_DEFAULT, MARK_NO_FINISH };
static intnat mark(intnat budget, enum mark_flag flag);

// call this once after calling mark with MARK_NO_FINISH
static void mark_finish (void)
{
  (void)mark(1, MARK_DEFAULT);
}

#define EPHE_MARK_DEFAULT false
#define EPHE_MARK_FORCE_ALIVE true

/* Scan the 'todo' ephemeron list for the current domain, for
 * ephemeron round `round`, looking for data values which the
 * ephemeron preserves. Any such ephemerons are moved to the 'live'
 * list.
 *
 * If this domain has already scanned some ephemerons for this round,
 * continue from where it left off (using the cursor). Otherwise,
 * start from the head of the todo list.
 *
 * If `force_alive` is true (EPHE_MARK_FORCE_ALIVE) then mark all
 * ephemerons and their data values.
 *
 * Returns the remaining budget.
 */

/* See Note [Ephemeron marking rounds] in weak.h. */
static intnat ephe_mark (intnat budget, uintnat round,
                         /* Forces ephemerons and their data to be alive */
                         bool force_alive)
{
  value* prev_linkp;
  caml_domain_state* domain_state = Caml_state;
  size_t scanned = 0, preserved = 0;

  CAMLassert(caml_ephe_marking_ongoing());
  if (domain_state->ephe_info->cursor.round == round &&
      !force_alive) {
    prev_linkp = domain_state->ephe_info->cursor.todop;
  } else {
    prev_linkp = &domain_state->ephe_info->todo;
  }
  value next = *prev_linkp;
  bool must_mark_again = false;
  while (next != 0 && budget > 0) {

    /* TODO: this reproduces much of caml_ephe_clean; can we share code? */

    value ephe = next;
    next = Ephe_link(ephe);
    CAMLassert (Tag_val(ephe) == Abstract_tag);
    header_t hd = Hd_val(ephe);
    bool preserve_data = true;

    /* TODO: move to the 'live' list if the data value is already
     * marked? */

    if (force_alive)
      caml_darken (domain_state, ephe, 0);

    /* If ephemeron is unmarked, data is dead */
    if (is_unmarked(ephe)) preserve_data = false;

    mlsize_t i, size = Wosize_hd(hd);
    for (i = CAML_EPHE_FIRST_KEY; i < size; i++) {
      if (!preserve_data) break;
      value key = Field(ephe, i);
    ephemeron_again:
      if (key != caml_ephe_none && Is_block(key)) {
        if (Tag_val(key) == Forward_tag) {
          value f = Forward_val(key);
          if (Is_block(f)) {
            if (Tag_val(f) == Forward_tag || Tag_val(f) == Lazy_tag ||
                Tag_val(f) == Forcing_tag || Tag_val(f) == Double_tag) {
              /* Do not short-circuit the pointer */
            } else {
              /* See Note [Ephemerons at minor GC] in weak.c. */
              Field(ephe, i) = key = f;
              goto ephemeron_again;
            }
          }
        } else if (Tag_val (key) == Infix_tag) {
          key -= Infix_offset_val (key);
        }
        /* Ephemerons with young keys cannot be in the todo set because
           they were allocated after last minor GC, which is after the
           start of the major GC cycle.
           Weak arrays can have young keys but they have no data, so it
           doesn't matter whether we decide to erase their data.
        */
        CAMLassert (!Is_young(key) || Ephe_data(ephe) == caml_ephe_none);
        if (is_unmarked (key))
          preserve_data = false;
      }
    }
    /* TODO: budget. The right thing is not obvious. See ocaml/ocaml#14610. */

    if (force_alive) preserve_data = true;

    if (preserve_data) {
      value data = Ephe_data(ephe);
      if (data != caml_ephe_none && Is_block(data)) {
        caml_darken (domain_state, data, 0);
        if (!domain_state->marking_done) {
          /* We try to mark the data fully (as budget allows); this
             can mark the keys of some ephemerons that are later in
             the todo list, which would otherwise have to wait for the
             next round.
             This is important in the happy path where ephemerons occur
             in the list in dependency order, so a single round suffices
             to mark all the live ones.
          */
          budget = mark(budget, MARK_NO_FINISH);
          must_mark_again = true;
        }
      }
      /* Move to 'live' list */
      caml_ephe_list_cons_inplace(ephe, &domain_state->ephe_info->live);
      /* Remove from 'todo' list */
      *prev_linkp = next;

      ++ preserved;
    } else {
      /* Leave this ephemeron on the 'todo' list */
      prev_linkp = &Ephe_link(ephe);
    }
    ++ scanned;
  }

  if (must_mark_again) {
    CAMLassert(!domain_state->marking_done);
    mark_finish();
  }

  caml_gc_log
  ("Mark Ephemeron: %s. Ephemeron round=%"CAML_PRIuNAT
   " examined=%" CAML_PRIuSZT " preserved=%" CAML_PRIuSZT " ",
   domain_state->ephe_info->cursor.round == round ?
     "Continued from cursor" : "Discarded cursor",
   round, scanned, preserved);

  domain_state->ephe_info->cursor.round = round;
  domain_state->ephe_info->cursor.todop = prev_linkp;

  return budget;
}

static intnat ephe_sweep (caml_domain_state* domain_state, intnat budget)
{
  CAMLassert (caml_gc_phase == Phase_sweep_ephe);

  while (domain_state->ephe_info->todo != 0 && budget > 0) {
    /* pop the first ephemeron from the todo list */
    value ephe = caml_ephe_list_pop(&domain_state->ephe_info->todo);

    CAMLassert (Tag_val(ephe) == Abstract_tag);
    if (is_unmarked(ephe)) {
      /* The whole ephemeron is dead; simply drop it */
      budget -= 1;
    } else {
      caml_ephe_clean(ephe);
      /* Move to live list */
      caml_ephe_list_cons_inplace(ephe, &domain_state->ephe_info->live);
      budget -= Whsize_val(ephe);
    }
  }
  return budget;
}

/*******************************************************************************
 * Orphaning and adoption
 ******************************************************************************/

/* Note [Orphaned work never outlives a cycle]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   A terminating domain (caml_domain_terminate in domain.c) finishes its
   sweeping and marking and then hands over what it still owns:
   - its ephemerons, via caml_orphan_ephemerons, to
     orph_structs.ephe_list_live;
   - its finalisers (final_info), via caml_orphan_finalisers, to
     orph_structs.final_info;
   - its pools and large blocks, via caml_orphan_shared_heap (shared_heap.c).
   Running domains adopt the first two in adopt_orphaned_work, at the start
   of every slice, at mark_again, and when marking starts. Orphaned pools are
   adopted at the end of a cycle (caml_cycle_heap) or by the allocator; see
   Note [Orphaned pools] in shared_heap.c.

   Invariant: orphaned ephemerons and finalisers are adopted in the cycle in
   which they were orphaned. Every completion predicate (is_complete_phase_*)
   requires no_orphaned_work(), so no phase, and in particular no cycle, can
   end while orphans are waiting (#14813).

   Why this matters:
   - Ephemerons are orphaned in a state that needs no further ephemeron work
     in this cycle. During ephemeron marking, caml_orphan_ephemerons forces
     every todo ephemeron and its data alive (EPHE_MARK_FORCE_ALIVE), so the
     orphans take no part in ephemeron rounds; in Phase_sweep_ephe it sweeps
     them completely. Either way every orphaned ephemeron is MARKED, and
     adopt_orphaned_work checks this in debug builds. An orphan left over a
     colour rotation would become UNMARKED on a list that nobody marks or
     sweeps.
   - Finalisers are orphaned only in Phase_sweep_main or
     Phase_sweep_and_mark_main (caml_orphan_finalisers ends the current cycle
     first if necessary), before any finalise-first or finalise-last update
     of this cycle. num_domains_orphaning_finalisers is non-zero while a
     domain is orphaning, and Phase_sweep_and_mark_main cannot end while it
     is, so the adopter examines the finalisable values in Phase_mark_final
     like its own. The orphaning domain decrements the final-update counters
     it has not yet decremented. An adopter that has already done its
     updates (a terminating domain adopting back, when it is the last one)
     re-increments them and clears its updated flags.

   (W1) A terminating domain does not adopt, unless it is the last domain.
   (W2) Orphaning can create marking work (ephemerons and data forced
        alive), so caml_domain_terminate loops until both its marking and its
        sweeping are done.
   (W3) no_orphaned_work() reads the lists with acquire loads and no lock;
        changes to the lists take orphaned_lock.
*/

/* These are biased data structures left over from terminating domains.

   Synchronization:
   - operations that mutate the structure
     (adding new orphaned values or adopting orphans)
     are protected from each other using [orphaned_lock];
     this is simpler than using atomic lists, and not performance-sensitive
   - the read-only function [no_orphaned_work()] uses atomic accesses
     to avoid taking a lock (it is called more often)
 */
static struct {
  value _Atomic ephe_list_live;
  struct caml_final_info * _Atomic final_info;
} orph_structs = {0, NULL};

static caml_plat_mutex orphaned_lock = CAML_PLAT_MUTEX_INITIALIZER;

#ifdef DEBUG
static void orph_ephe_list_verify_status (int status)
{
  caml_plat_lock_blocking(&orphaned_lock);

  value v = orph_structs.ephe_list_live;

  while (v) {
    CAMLassert (Tag_val(v) == Abstract_tag);
    CAMLassert (Has_status_val(v, status));
    v = Ephe_link(v);
  }
  caml_plat_unlock(&orphaned_lock);
}
#endif

void caml_orphan_ephemerons (caml_domain_state* domain_state)
{
  CAMLassert (caml_gc_phase != Phase_sweep_main);

  struct caml_ephe_info* ephe_info = domain_state->ephe_info;
  if (ephe_info->todo == 0 &&
      ephe_info->live == 0)
    return;

  if (caml_ephe_marking_ongoing()) {
    if (ephe_info->todo) {
      /* Force all ephemerons and their data on todo list to be alive */
      while (ephe_info->todo) {
        ephe_mark(100000, 0, EPHE_MARK_FORCE_ALIVE);
      }
      ephe_todo_list_emptied (domain_state);
    }
  } else if (caml_gc_phase == Phase_sweep_ephe) {
    if (ephe_info->todo) {
      /* Ensure that the ephemerons of this domain are swept/cleaned, in
         case they stay orphaned until the next GC cycle. This mirrors
         the logic in [major_collection_slice] for [Phase_sweep_ephe]. */
      while (ephe_info->todo) {
        ephe_sweep(domain_state, 100000);
      }
      (void)caml_atomic_counter_decr(&num_domains_to_ephe_sweep);
    }
  } else {
    /* other phases do not use a ephemeron todo-list */
    CAMLassert(ephe_info->todo == 0);
  }
  CAMLassert (ephe_info->todo == 0);

  if (ephe_info->live) {
    value live_tail = caml_ephe_list_tail(ephe_info->live);

    caml_plat_lock_blocking(&orphaned_lock);
    orph_structs.ephe_list_live = caml_ephe_list_append_seg(
      ephe_info->live, live_tail, orph_structs.ephe_list_live);
    ephe_info->live = 0;
    caml_plat_unlock(&orphaned_lock);
  }

  CAMLassert (ephe_info->live == 0);
  CAMLassert (ephe_info->todo == 0);
}

void caml_orphan_finalisers (caml_domain_state* domain_state)
{
  struct caml_final_info* f = domain_state->final_info;

  if (f->todo_head != NULL || f->first.size != 0 || f->last.size != 0) {
    /* have some final structures */
    (void)caml_atomic_counter_incr(&num_domains_orphaning_finalisers);
    /* At present, we only call this function (during
     * domain_terminate) after caml_finish_marking(), so should be in
     * Phase_sweep_and_mark_main. However, we shouldn't rely on that;
     * if we're not in a mark/sweep phase then we should force the
     * current cycle into one. */
    if (caml_gc_phase != Phase_sweep_main &&
        caml_gc_phase != Phase_sweep_and_mark_main) {
      /* Force a major GC cycle to simplify constraints for orphaning
         finalisers. See note attached to the declaration of
         [num_domains_orphaning_finalisers] variable in major_gc.c */
      caml_finish_major_cycle(0);
    }
    CAMLassert(caml_gc_phase == Phase_sweep_main ||
               caml_gc_phase == Phase_sweep_and_mark_main);
    CAMLassert (!f->updated_first);
    CAMLassert (!f->updated_last);

    /* Add the finalisers to [orph_structs] */
    caml_plat_lock_blocking(&orphaned_lock);
    f->next = orph_structs.final_info;
    orph_structs.final_info = f;
    caml_plat_unlock(&orphaned_lock);

    /* Create a dummy final info */
    f = domain_state->final_info = caml_alloc_final_info();
    (void)caml_atomic_counter_decr(&num_domains_orphaning_finalisers);
  }

  /* [caml_orphan_finalisers] is called in a while loop in
     [caml_domain_terminate].
     We take care to decrement the [num_domains_to_final_update*] counters only
     if we have not already decremented them for the current cycle. */
  if(!f->updated_first) {
    (void)caml_atomic_counter_decr(&num_domains_to_final_update_first);
    f->updated_first = 1;
  }
  if(!f->updated_last) {
    (void)caml_atomic_counter_decr(&num_domains_to_final_update_last);
    f->updated_last = 1;
  }
}

static int no_orphaned_work (void)
{
  return
    atomic_load_acquire(&orph_structs.ephe_list_live) == 0 &&
    atomic_load_acquire(&orph_structs.final_info) == NULL;
}

static void adopt_orphaned_work (void)
{
  caml_domain_state* domain_state = Caml_state;
  value orph_ephe_list_live;
  struct caml_final_info *f, *myf, *temp;

  /* There is no point for a terminating domain to adopt, unless it is the last
     one (runtime shutting down). */
  /* See Note [Orphaned work never outlives a cycle]. */
  if (caml_domain_is_terminating() && !caml_domain_alone())
    return;

#ifdef DEBUG
  /* We mark ephemerons before orphaning them,
     and always re-adopt them during the same cycle. */
  orph_ephe_list_verify_status(caml_global_heap_state.MARKED);
#endif

  if (no_orphaned_work())
    return;

  caml_plat_lock_blocking(&orphaned_lock);

  orph_ephe_list_live = orph_structs.ephe_list_live;
  orph_structs.ephe_list_live = 0;

  f = orph_structs.final_info;
  orph_structs.final_info = NULL;

  caml_plat_unlock(&orphaned_lock);

  if (orph_ephe_list_live) {
    caml_ephe_list_append_inplace(
      orph_ephe_list_live,
      &domain_state->ephe_info->live);
  }

  while (f != NULL) {
    myf = domain_state->final_info;

    if (myf->updated_first){
      (void)caml_atomic_counter_incr(&num_domains_to_final_update_first);
      myf->updated_first = 0;
    }
    if (myf->updated_last){
      (void)caml_atomic_counter_incr(&num_domains_to_final_update_last);
      myf->updated_last = 0;
    }

    if (f->todo_head) {
      /* Adopt the finalising set. */
      if (myf->todo_tail == NULL) {
        CAMLassert(myf->todo_head == NULL);
        myf->todo_head = f->todo_head;
        myf->todo_tail = f->todo_tail;
      } else {
        myf->todo_tail->next = f->todo_head;
        myf->todo_tail = f->todo_tail;
      }
    }

    /* Adopt the finalisable set */
    if (f->first.young > 0) {
      caml_final_merge_finalisable (&f->first, &myf->first);
    }
    if (f->last.young > 0) {
      caml_final_merge_finalisable (&f->last, &myf->last);
    }

    temp = f;
    f = f->next;
    caml_stat_free (temp);
  }
}

/*******************************************************************************
 * Pacing
 ******************************************************************************/

/* Note [Major GC pacing]
   ~~~~~~~~~~~~~~~~~~~~~~
   The major GC must finish each cycle before the heap grows beyond the
   overhead allowed by caml_percent_free ("o", space_overhead, default 120).
   Pacing turns allocation into an amount of GC work, and makes the domains
   do that work in slices. Work is counted in work units, which are roughly
   words: a field scanned or a header marked, a word of a block that is not
   scanned, a word of a block that survives sweeping.

   Two global counters, alloc_counter and work_counter, wrap around and are
   compared with diffmod. At the start of every slice,
   update_major_slice_work converts this domain's allocation since its
   previous slice into work and adds it to alloc_counter. It also adds the
   work done outside slices (darkening by the write barrier, sweeping by the
   allocator) to work_counter. Each chunk of work done in a slice is added to
   work_counter by commit_major_slice_work. alloc_counter - work_counter is
   how far the GC is behind.

   The conversion, derived in update_major_slice_work, with H the heap
   words of the calling domain:
     free memory at cycle start   FM = H * o / (100 + o)
     garbage made per cycle       G  = 2/3 * FM   (steady state)
     work per cycle               TW = H + H * 100 / (100 + o)
                                       (sweep the heap, mark the live part)
     work per word allocated      TW / G = 3 * (200 + o) / (2 * o)
   H cancels out: at the default o = 120, each word allocated adds 4 units.
   Dependent memory (caml_alloc_dependent_memory) adds
   dependent_allocated / dependent_size * TW * (100 + o) / o, and custom
   block resources (caml_adjust_gc_speed) add extra_heap_resources * TW, that
   is, one cycle's work when the resources reach their limit. The largest of
   the three is added. Words allocated inside Gc.ramp_up are counted as
   suspended and are charged only when Gc.ramp_down resumes them.

   An automatically triggered slice (and Gc.major_slice 0) sets
   slice_target = alloc_counter and works until work_counter reaches it.
   Because both counters are global, work done by any domain shortens every
   domain's slice, and domains that allocate little do work on behalf of
   those that allocate a lot (#11903). A slice with an explicit size
   (Gc.major_slice n, opportunistic slices, forced cycles) gets a budget of
   that size instead. get_major_slice_work hands out work in chunks of at
   most Chunk_size units; in an interruptible slice it returns 0 as soon as
   an interrupt is pending.

   (W1) Catch-up: if alloc_counter is more than 2 * TW ahead, work_counter
        is advanced so that the lag becomes TW. This band-aid, for pacing
        problems revealed by mark delay (#13580), forgives debt; it never
        adds work.
   (W2) Idle: a domain that has finished sweeping before marking starts
        commits nominal work, consuming slice budget but doing nothing, until
        work_counter reaches work_counter_min_before_mark, which is set to
        caml_small_heap_limit units past work_counter at the start of the
        cycle. Nominal work is only committed up to a slice's target or
        budget, so on a small heap marking waits until enough has been
        allocated. See Note [Major GC phases and mark delay] in major_gc.h.
   (W3) After a synchronous collection (Gc.major, Gc.full_major,
        Gc.compact), caml_reset_major_pacing sets both counters to the larger
        of the two, so that debt from before the collection is not paid twice
        (#13736), and recomputes work_counter_min_before_mark.
   (W4) H is this domain's own heap, not the whole heap. It cancels out of the
        allocation term, but not out of TW in the dependent and custom terms
        and in the catch-up threshold.
   (W5) pool_sweep (shared_heap.c) charges only for blocks that survive, and
        nothing for garbage and free slots, whereas TW assumes that sweeping
        costs H.
*/

/* These two counters keep track of how much work the GC is supposed to
   do in order to keep up with allocation. Both are in GC work units.
   `alloc_counter` increases when we allocate: the number of words allocated
   is converted to GC work units and added to this counter.
   `work_counter` increases when the GC has done some work.
   The difference between the two is how much the GC is lagging behind
   (or in advance of) allocations.
   These counters can wrap around (see function `diffmod`) as long as they
   don't get too far apart, which is guaranteed by the limited size of
   memory.
*/
static atomic_uintnat alloc_counter;
static atomic_uintnat work_counter;

/* Value of work_counter at the latest color rotation (start of sweep)
   and number of allocations done during the latest sweep phase.
   Not atomic because these are only accessed in stw. */
static uintnat work_counter_at_sweep_start;
static uintnat latest_sweep_allocs;

/* Small-memory mode: at the end of sweeping, we will not switch to
   Phase_sweep_and_mark_main (and thus will stay in the Idle sub-state) until
   work_counter has reached this value. */
static atomic_uintnat work_counter_min_before_mark;

static inline intnat max2 (intnat a, intnat b)
{
  if (a > b){
    return a;
  }else{
    return b;
  }
}

static inline intnat min2 (intnat a, intnat b)
{
  if (a < b){
    return a;
  }else{
    return b;
  }
}

static inline intnat max3(intnat a, intnat b, intnat c)
{
  if (a > b){
    return max2 (a, c);
  }else{
    return max2 (b, c);
  }
}

/* Take two natural numbers n1 and n2 and let N = 2^{64}.
   Assume that n1 and n2 are not too far apart (less than N/2).
   Given unsigned numbers x1 = n1 modulo N and x2 = n2 modulo N, return
   the (signed) difference between n1 and n2.
*/
static inline intnat diffmod (uintnat x1, uintnat x2)
{
  return (intnat) (x1 - x2);
}

/* Initialize the counters for GC pacing.
   This is for use in caml_init_gc, when everything is still single-threaded.
   caml_small_heap_limit must be initialized before calling this function.
*/
void caml_init_major_pacing (void)
{
  alloc_counter = 0;
  work_counter = 0;
  caml_gc_log ("work_counter: initialize to 0");
  work_counter_min_before_mark = caml_small_heap_limit;
}

/* Reset the work and alloc counters to be equal to each other, by
 * setting them both equal to the "larger" (in the wrapping-around
 * sense we are using here for work_counter and alloc_counter).
 *
 * For use at times when we have disturbed the major GC from its usual
 * pacing and tempo, for example, after any synchronous major
 * collection.
 *
 * add_overhead is true if the latest collection was synchronous
 * (with caml_gc_full_major) and thus the sweep phase counted only the
 * live data (with no floating garbage).
 */

void caml_reset_major_pacing(bool add_overhead)
{
  bool res;
  uintnat target;
  do {
    uintnat alloc = atomic_load(&alloc_counter);
    uintnat work = atomic_load(&work_counter);
    target = alloc;
    if (diffmod(work, alloc) > 0) {
      target = work;
    }
    res = (atomic_compare_exchange_strong(&alloc_counter, &alloc, target) &&
           atomic_compare_exchange_strong(&work_counter, &work, target));
  } while (!res);
  caml_gc_log ("work_counter: reset to %" CAML_PRIuNAT, target);
  uintnat virtual_sweep_work = latest_sweep_allocs;
  if (add_overhead){
    virtual_sweep_work = virtual_sweep_work / 100 * (100 + caml_percent_free);
  }
  work_counter_min_before_mark =
    target + max2 (virtual_sweep_work, caml_small_heap_limit);
}

/* The [log_events] parameter is used to disable writing to the ring for two
   reasons:
   1. To prevent spamming the ring with numerous events generated during
      an opportunistic GC slice.
   2. To avoid logging events when the calling domain is not part of the
      Stop-The-World (STW) participant set. If the domain is not part of
      the STW set, the ring could be torn down concurrently while this domain
      attempts to write to it. */
static void
update_major_slice_work(intnat howmuch,
                        int may_access_gc_phase,
                        int log_events /* log events to the ring? */)
{
  intnat alloc_work, dependent_work, extra_work, new_work;
  intnat my_alloc_count, my_alloc_direct_count, my_dependent_count;
  intnat my_alloc_suspended_count, my_alloc_resumed_count;
  double my_extra_count;
  caml_domain_state *dom_st = Caml_state;
  uintnat heap_words, heap_size, heap_sweep_words, total_cycle_work;
  uintnat percent_free;

  my_alloc_count = dom_st->allocated_words;
  my_alloc_direct_count = dom_st->allocated_words_direct;
  my_alloc_suspended_count = dom_st->allocated_words_suspended;
  my_alloc_resumed_count = dom_st->allocated_words_resumed;
  my_dependent_count = dom_st->dependent_allocated;
  my_extra_count = dom_st->extra_heap_resources;

  dom_st->stat_major_words += dom_st->allocated_words;
  dom_st->current_ramp_up_allocated_words_diff +=
    dom_st->allocated_words_suspended;

  dom_st->allocated_words = 0;
  dom_st->allocated_words_direct = 0;
  dom_st->allocated_words_suspended = 0;
  dom_st->allocated_words_resumed = 0;
  dom_st->dependent_allocated = 0;
  dom_st->extra_heap_resources = 0.0;

  /* See Note [Major GC pacing]. */
  /*
     Free memory at the start of the GC cycle (garbage + free list) (assumed):
                 FM = heap_words * caml_percent_free
                      / (100 + caml_percent_free)

     Assuming steady state and enforcing a constant allocation rate, then
     FM is divided in 2/3 for garbage and 1/3 for free list.
              G = 2 * FM / 3
     G is also the amount of memory that will be used during this cycle
     (still assuming steady state).

     Proportion of G consumed since the previous slice:
              PH = dom_st->allocated_words / G
                = dom_st->allocated_words * 3 * (100 + caml_percent_free)
                  / (2 * heap_words * caml_percent_free)
     Proportion of extra-heap resources consumed since the previous slice:
              PE = dom_st->extra_heap_resources
     Proportion of total work to do in this slice:
              P  = max (PH, PE)
     Amount of marking work for the GC cycle:
              MW = heap_words * 100 / (100 + caml_percent_free)
     Amount of sweeping work for the GC cycle:
              SW = heap_sweep_words
     Amount of total work for the GC cycle:
              TW = MW + SW
              = heap_words * 100 / (100 + caml_percent_free) + heap_sweep_words

     Amount of time to spend on this slice:
                 T = P * TT

     Since we must do TW amount of work in TT time, the amount of work done
     for this slice is:
                 S = P * TW
  */
  heap_size = caml_heap_size(dom_st->shared_heap);
  heap_words = Wsize_bsize(heap_size);
  heap_sweep_words = heap_words;
  percent_free = atomic_load(&caml_percent_free);

  total_cycle_work =
    heap_sweep_words
    + (uintnat) ((double) heap_words * 100.0 / (100.0 + percent_free));

  if (heap_words > 0) {
    double alloc_ratio =
      total_cycle_work
      * 3.0 * (100 + percent_free)
      / heap_words / percent_free / 2.0;
    intnat current_alloc_count =
      my_alloc_count - my_alloc_suspended_count + my_alloc_resumed_count;
    CAMLassert (current_alloc_count >= 0);
    alloc_work = (intnat) (current_alloc_count * alloc_ratio);
  } else {
    alloc_work = 0;
  }

  if (dom_st->dependent_size > 0) {
    double dependent_ratio =
      total_cycle_work
      * (100 + percent_free)
        / (double)dom_st->dependent_size / (double)percent_free;
    dependent_work = (intnat) (my_dependent_count * dependent_ratio);
  }else{
    dependent_work = 0;
  }

  extra_work = (intnat) (my_extra_count * (double) total_cycle_work);

  CAML_GC_MESSAGE(SLICESIZE, "heap_words = %" CAML_PRIuNAT "\n",
                  heap_words);
  CAML_GC_MESSAGE(SLICESIZE, "allocated_words = %" CAML_PRIdNAT "\n",
                   my_alloc_count);
  CAML_GC_MESSAGE(SLICESIZE, "allocated_words_direct = %" CAML_PRIdNAT "\n",
                   my_alloc_direct_count);
  CAML_GC_MESSAGE(SLICESIZE, "allocated_words_suspended = %" CAML_PRIdNAT "\n",
                   my_alloc_suspended_count);
  CAML_GC_MESSAGE(SLICESIZE, "allocated_words_resumed = %" CAML_PRIdNAT "\n",
                   my_alloc_resumed_count);
  CAML_GC_MESSAGE(SLICESIZE, "alloc work-to-do = %" CAML_PRIdNAT "\n",
                   alloc_work);
  CAML_GC_MESSAGE(SLICESIZE, "dependent_words = %" CAML_PRIdNAT "\n",
                   my_dependent_count);
  CAML_GC_MESSAGE(SLICESIZE, "dependent work-to-do = %" CAML_PRIdNAT "\n",
                  dependent_work);
  CAML_GC_MESSAGE(SLICESIZE, "extra_heap_resources = %" CAML_PRIuNAT "u\n",
                  (uintnat) (my_extra_count * 1000000));
  CAML_GC_MESSAGE(SLICESIZE, "extra work-to-do = %" CAML_PRIdNAT "\n",
                  extra_work);

  new_work = max3 (alloc_work, dependent_work, extra_work);
  atomic_fetch_add (&alloc_counter, new_work);

  uintnat work_done_between_slices =
    mark_work_done_between_slices() +
    sweep_work_done_between_slices();
  atomic_fetch_add (&work_counter, work_done_between_slices);

  /* If the work_counter is falling far behind the alloc_counter,
   * artificially catch up some of the difference. This is a band-aid
   * for general GC pacing problems revealed by the mark-delay changes
   * (PR #13580). */
  int64_t pending = diffmod(atomic_load(&alloc_counter),
                             atomic_load(&work_counter));
  if (pending > (int64_t)total_cycle_work * 2) {
    intnat catchup = pending - total_cycle_work;
    CAML_GC_MESSAGE(SLICESIZE,
                    "work counter %"CAML_PRIuNAT" falling behind "
                    "alloc counter %"CAML_PRIuNAT" by more than "
                    "twice a total cycle's work %"CAML_PRIuNAT"; "
                    "catching up by %"CAML_PRIdNAT"\n",
                    atomic_load(&work_counter),
                    atomic_load(&alloc_counter),
                    total_cycle_work, catchup);
    atomic_fetch_add (&work_counter, catchup);
    caml_gc_log ("work_counter: advance to %" CAML_PRIuNAT, work_counter);
  }

  if (howmuch == AUTO_TRIGGERED_MAJOR_SLICE ||
      howmuch == GC_CALCULATE_MAJOR_SLICE) {
    dom_st->slice_target = atomic_load (&alloc_counter);
    dom_st->slice_budget = 0;
  }else{
    /* forced or opportunistic GC slice with explicit quantity */
    dom_st->slice_target = atomic_load (&work_counter);  /* already reached */
    dom_st->slice_budget = howmuch;
  }

  caml_gc_log("Updated major work: [%c] "
              " %" CAML_PRIuNAT " heap_words, "
              " %" CAML_PRIdNAT " allocated, "
              " %" CAML_PRIdNAT " allocated (direct), "
              " %" CAML_PRIdNAT " allocated (suspended), "
              " %" CAML_PRIdNAT " allocated (resumed), "
              " %" CAML_PRIdNAT " alloc_work, "
              " %" CAML_PRIdNAT " dependent_work, "
              " %" CAML_PRIdNAT " extra_work, "
              " %" CAML_PRIuNAT " work counter %s, "
              " %" CAML_PRIuNAT " alloc counter, "
              " %" CAML_PRIdNAT " slice target, "
              " %" CAML_PRIdNAT " slice budget"
              ,
              caml_gc_phase_char(may_access_gc_phase),
              heap_words, my_alloc_count, my_alloc_direct_count,
              my_alloc_suspended_count, my_alloc_resumed_count,
              alloc_work, dependent_work, extra_work,
              atomic_load (&work_counter),
              diffmod (work_counter, alloc_counter) > 0
                ? "[ahead]" : "[behind]",
              atomic_load (&alloc_counter),
              dom_st->slice_target, dom_st->slice_budget
              );

  if (log_events) {
    CAML_EV_COUNTER(EV_C_MAJOR_HEAP_WORDS, (uintnat)heap_words);
    CAML_EV_COUNTER(EV_C_MAJOR_ALLOCATED_WORDS, my_alloc_count);
    CAML_EV_COUNTER(EV_C_MAJOR_DIRECT_ALLOCATED_WORDS, my_alloc_direct_count);
    CAML_EV_COUNTER(EV_C_MAJOR_SUSPENDED_ALLOCATED_WORDS,
                    my_alloc_suspended_count);
    CAML_EV_COUNTER(EV_C_MAJOR_RESUMED_ALLOCATED_WORDS,
                    my_alloc_resumed_count);
    CAML_EV_COUNTER(EV_C_MAJOR_ALLOCATED_WORK, alloc_work);
    CAML_EV_COUNTER(EV_C_MAJOR_DEPENDENT_WORK, dependent_work);
    CAML_EV_COUNTER(EV_C_MAJOR_EXTRA_WORK, extra_work);
    CAML_EV_COUNTER(EV_C_MAJOR_WORK_COUNTER, atomic_load (&work_counter));
    CAML_EV_COUNTER(EV_C_MAJOR_ALLOC_COUNTER, atomic_load (&alloc_counter));
    CAML_EV_COUNTER(EV_C_MAJOR_SLICE_TARGET, dom_st->slice_target);
    CAML_EV_COUNTER(EV_C_MAJOR_SLICE_BUDGET, dom_st->slice_budget);
  }
}

#define Chunk_size 0x4000

typedef enum {
  Slice_uninterruptible,
  Slice_interruptible,
  Slice_opportunistic
} collection_slice_mode;

static intnat get_major_slice_work(collection_slice_mode mode){
  caml_domain_state *dom_st = Caml_state;

  if (mode == Slice_interruptible && caml_incoming_interrupts_queued())
    return 0;

  /* calculate how much work remains to do for this slice */
  intnat budget =
    max2 (diffmod (dom_st->slice_target, atomic_load (&work_counter)),
          dom_st->slice_budget);
  return min2(budget, Chunk_size);
}

/* Register the work done by a chunk of slice.
   Clear requested_global_major_slice if the work counter has caught up with
   the slice's target counter. */
static void commit_major_slice_work(intnat words_done) {
  caml_domain_state *dom_st = Caml_state;

  caml_gc_log ("Commit major slice work:  %" CAML_PRIdNAT " words_done, ",
               words_done);

  dom_st->slice_budget -= words_done;
  atomic_fetch_add (&work_counter, words_done);
  if (diffmod (dom_st->slice_target, atomic_load (&work_counter)) <= 0){
    /* We've done enough work by ourselves, no need to interrupt the other
       domains. */
    dom_st->requested_global_major_slice = 0;
  }
}

/*******************************************************************************
 * Marking
 ******************************************************************************/

/* NB the MARK_STACK_INIT_SIZE must be larger than the number of objects
   that can be in a pool, see POOL_WSIZE */
#define MARK_STACK_INIT_SIZE (1 << 12)

/* Note [Mark stack]
   ~~~~~~~~~~~~~~~~~
   The mark stack consists of two parts:
   1. the stack - a dynamic array of spans of fields that need to be marked, and
   2. the compressed stack - a bitset of fields that need to be marked.

   There is no grey colour. A block is grey when it is MARKED and some of
   its fields have still to be scanned; those fields are recorded on the
   mark stack of the domain that marked it. Each domain has its own mark
   stack (Caml_state->mark_stack) and only that domain uses it, so it needs
   no synchronisation. Domains do not share or steal marking work. Two
   domains may both reach and mark the same block: marking is idempotent,
   so both write the same header and scan the same fields, and the only
   cost is the duplicated scan.

   A span is a mark_entry, a range [start, end) of field addresses within
   one block. The bitset is held in an addrmap keyed by
   BITS_PER_WORD-aligned chunks of words.

   Entries name field addresses, not values: a field is read when its entry
   is processed, possibly long after the push. This is sound because of the
   deletion barrier. If the mutator overwrites a field after its block was
   marked, caml_modify darkens the old value; the new value is either MARKED
   (allocated after marking started) or reachable from the snapshot by
   another path, which the barrier protects in the same way. So a partly
   scanned range can be pushed back and resumed later (do_some_marking), and
   a range can be broken up into single addresses (compression).

   The stack is bounded relative to the heap size. When the stack
   overflows the bound, then entries from the stack are compressed and
   transferred into the compressed stack, expect for "large" entries,
   spans of more than BITS_PER_WORD entries, that are more compactly
   represented as spans and remain on the uncompressed stack.

   The bound is checked when the stack is full: realloc_mark_stack compares
   the size of the stack, not counting large entries, with
   1/caml_mark_stack_prune_factor (default 32; 0 turns compression off) of
   this domain's heap size, and above it calls mark_stack_prune. If that
   leaves the stack less than 2/3 full we are done; otherwise, or if the
   stack was below the bound, the stack grows by at least 50%. Only if the
   allocation fails and compression cannot free a slot is it a fatal error.

   When the stack is empty, the compressed stack is processed.
   The compressed stack iterator marks the point up to which
   compressed stack entries have already been processed.

   This happens in mark(), one chunk at a time. The iterator is advanced
   before the chunk's fields are darkened, because darkening may push,
   compress, and rebuild the addrmap.

   (W1) The bound is relative to this domain's heap, but a domain marks blocks
        in every domain's heap. Large entries have not counted towards the
        bound since #11284. Before #15327, a domain with a small heap marking
        many large blocks from other heaps could compress without making
        room, and overflow the stack; since then the stack grows when
        compression fails.
   (W2) mark_stack_push_block skips leading fields that hold no markable
        value, looking at no more than the first 8, and pushes nothing if
        that reaches the end of the block, as for [Some 42]. The fields
        skipped are counted as work done. A closure is scanned from the
        start of its environment, skipping its code pointers.
   (W3) do_some_marking does not push children directly: a 256-entry
        prefetch buffer sits between scanning and marking, so that a child's
        header is in cache by the time it is examined.
*/

typedef struct {
  value_ptr start;
  value_ptr end;
} mark_entry; /* represents fields in the span [start, end) */

struct mark_stack {
  mark_entry* stack;
  uintnat count;
  uintnat size;
  struct addrmap compressed_stack;
  addrmap_iterator compressed_stack_iter;
};

#ifdef DEBUG
#define Is_markable(v) \
    (CAMLassert (v != Debug_free_major), \
     Is_block(v) && !Is_young(v))
#else
#define Is_markable(v) (Is_block(v) && !Is_young(v))
#endif

/* Compressed mark stack

   We use a bitset, implemented as a hashtable storing word-sized
   integers (uintnat). Each integer represents a "chunk" of addresses
   that may or may not be present in the stack.
 */
static const uintnat chunk_mask = ~(uintnat)(BITS_PER_WORD-1);
static inline uintnat ptr_to_chunk(value_ptr ptr) {
  return ((uintnat)(ptr) / sizeof(value)) & chunk_mask;
}
static inline uintnat ptr_to_chunk_offset(value_ptr ptr) {
  return ((uintnat)(ptr) / sizeof(value)) & ~chunk_mask;
}
static inline value_ptr chunk_and_offset_to_ptr(uintnat chunk, uintnat offset) {
  return (value_ptr)((chunk + offset) * sizeof(value));
}

Caml_inline int add_addr(struct addrmap* amap, value_ptr ptr) {
  uintnat chunk = ptr_to_chunk(ptr);
  uintnat offset = ptr_to_chunk_offset(ptr);
  uintnat flag = (uintnat)1 << offset;
  int new_entry = 0;

  value* amap_pos = caml_addrmap_insert_pos(amap, chunk);

  if (*amap_pos == ADDRMAP_NOT_PRESENT) {
    new_entry = 1;
    *amap_pos = 0;
  }

  CAMLassert(ptr == chunk_and_offset_to_ptr(chunk, offset));

  if (!(*amap_pos & flag)) {
    *amap_pos |= flag;
  }

  return new_entry;
}

static void mark_stack_prune(struct mark_stack* stk)
{
  /* Since addrmap is (currently) using open address hashing, we cannot insert
     new compressed stack entries into an existing, partially-processed
     compressed stack. Thus, we create a new compressed stack and insert the
     unprocessed entries of the existing compressed stack into the new one. */
  uintnat old_compressed_entries = 0;
  struct addrmap new_compressed_stack = ADDRMAP_INIT;
  for (addrmap_iterator it = stk->compressed_stack_iter;
       caml_addrmap_iter_ok(&stk->compressed_stack, it);
       it = caml_addrmap_next(&stk->compressed_stack, it)) {
    value k = caml_addrmap_iter_key(&stk->compressed_stack, it);
    value v = caml_addrmap_iter_value(&stk->compressed_stack, it);
    caml_addrmap_insert(&new_compressed_stack, k, v);
    ++old_compressed_entries;
  }
  if (old_compressed_entries > 0) {
    caml_gc_log("Preserved %" CAML_PRIuNAT " compressed entries",
                old_compressed_entries);
  }
  caml_addrmap_clear(&stk->compressed_stack);
  stk->compressed_stack = new_compressed_stack;

  /* scan mark stack and compress entries */
  uintnat new_stk_count = 0, compressed_entries = 0, total_words = 0;
  for (uintnat i = 0; i < stk->count; i++) {
    mark_entry me = stk->stack[i];
    total_words += me.end - me.start;
    if (me.end - me.start > BITS_PER_WORD) {
      /* keep entry in the stack as more efficient and move to front */
      stk->stack[new_stk_count++] = me;
    } else {
      while(me.start < me.end) {
        compressed_entries += add_addr(&stk->compressed_stack,
                                       me.start);
        me.start++;
      }
    }
  }

  caml_gc_log("Compressed %" CAML_PRIuNAT " mark stack words into "
              "%" CAML_PRIuNAT " mark stack entries and "
              "%" CAML_PRIuNAT " compressed entries",
              total_words, new_stk_count,
              compressed_entries+old_compressed_entries);

  stk->count = new_stk_count;
  /* If every entry was large, compression frees nothing. */
  CAMLassert(stk->count <= stk->size);

  /* setup the compressed stack iterator */
  stk->compressed_stack_iter = caml_addrmap_iterator(&stk->compressed_stack);
}

static void realloc_mark_stack (struct mark_stack* stk)
{
  mark_entry* new;
  uintnat mark_stack_large_bsize = 0;
  uintnat mark_stack_bsize = stk->size * sizeof(mark_entry);
  uintnat local_heap_bsize = caml_heap_size(Caml_state->shared_heap);
  uintnat factor = caml_mark_stack_prune_factor;
  bool pruned = false;

  /* The mark stack is compressed, rather than grown, when it exceeds
   * a bound: 1/caml_mark_stack_prune_factor of this domain's own
   * major heap size (PR #11284). Compression leaves large entries in
   * place. So once the stack reaches the bound, we count its large
   * entries: they are not counted against the bound, and the stack
   * is sized to keep room for them.
   *
   * TODO: a domain also marks blocks in other domains' heaps, so the
   * bound is not useful for many common multidomain workloads. */
  /* See Note [Mark stack]. */
  if (factor > 0 && mark_stack_bsize >= local_heap_bsize / factor) {
    for (uintnat i = 0; i < stk->count; ++i) {
      mark_entry* me = &stk->stack[i];
      if (me->end - me->start > BITS_PER_WORD)
        mark_stack_large_bsize += sizeof(mark_entry);
    }
  }

  if (factor > 0 &&
      mark_stack_bsize - mark_stack_large_bsize >= local_heap_bsize / factor) {
    /* Lots of small mark stack entries; compress the mark stack. */
    caml_gc_log ("Mark stack size is %" CAML_PRIuNAT " bytes (> major heap "
                 "size of this domain %" CAML_PRIuNAT " bytes / %"
                 CAML_PRIuNAT "). Compressing...\n",
                 mark_stack_bsize, local_heap_bsize, factor);
    mark_stack_prune(stk);
    /* Only stop here if compression left the stack under 2/3 full.
     * Otherwise we could compress repeatedly, freeing little each time. */
    if (stk->size > stk->count + stk->count / 2)
      return;
    pruned = true;
  }

  /* Either the mark stack was below the bound or it did not
   * compress. Grow it by at least 50%. */
  uintnat target_bsize = (mark_stack_bsize - mark_stack_large_bsize) * 2
                            + mark_stack_large_bsize;
  if (target_bsize < mark_stack_bsize + mark_stack_bsize / 2)
    target_bsize = mark_stack_bsize + mark_stack_bsize / 2;
  caml_gc_log ("Growing mark stack to %" CAML_PRIuNAT "k bytes"
               "(large block %" CAML_PRIuNAT "k bytes)\n",
               target_bsize / 1024, mark_stack_large_bsize / 1024);

  new = (mark_entry*) caml_stat_resize_noexc ((char*) stk->stack,
                                              target_bsize);
  if (new != NULL) {
    stk->stack = new;
    stk->size = target_bsize / sizeof(mark_entry);
    return;
  }

  /* If we have already compressed the mark stack, compressing it
   * again cannot make more room. */
  if (!pruned) {
    caml_gc_log ("No room for growing mark stack. Compressing...\n");
    mark_stack_prune(stk);
  }
  if (stk->count == stk->size)
    caml_fatal_error("no room to grow the mark stack");
}

/* This function is used for reads that may race with a concurrent `caml_modify`
   from the mutator. Without this, TSan would flag it as a race (see section
   3.2 of comment in tsan.c); however, we have decided that these races are
   benign. We therefore use this function instead, ensuring that the read is
   not seen by TSan. */
static CAMLno_tsan
#if defined(WITH_THREAD_SANITIZER)
Caml_noinline
#endif
value volatile_load_uninstrumented(volatile value* p) {
  return *p;
}

Caml_inline void mark_stack_push_range(struct mark_stack* stk,
                                       value_ptr start, value_ptr end)
{
  mark_entry* me;

  if (stk->count == stk->size)
    realloc_mark_stack(stk);

  me = &stk->stack[stk->count++];
  me->start = start;
  me->end = end;
}

/* returns the work done by skipping unmarkable objects */
static intnat mark_stack_push_block(struct mark_stack* stk, value block)
{
  int i, end;
  uintnat block_wsz = Wosize_val(block), offset = 0;

  if (Tag_val(block) == Closure_tag) {
    /* Skip the code pointers and integers at beginning of closure;
       start scanning at the first word of the environment part. */
    offset = Start_env_closinfo(Closinfo_val(block));

    CAMLassert(offset <= Wosize_val(block)
      && offset >= Start_env_closinfo(Closinfo_val(block)));
  }

  CAMLassert(Has_status_val(block, caml_global_heap_state.MARKED));
  CAMLassert(Is_block(block));
  CAMLassert(!Is_young(block));
  CAMLassert(Tag_val(block) != Infix_tag);
  CAMLassert(Scannable_val(block));
  CAMLassert(Tag_val(block) != Cont_tag);

  /* Optimisation to avoid pushing small, unmarkable objects such as
     [Some 42] into the mark stack. */
  end = (block_wsz < 8 ? block_wsz : 8);

  for (i = offset; i < end; i++) {
    value v = volatile_load_uninstrumented(&Field(block, i));

    if (Is_markable(v))
      break;
  }

  if (i == block_wsz){
    /* nothing left to mark and credit header */
    return Whsize_wosize(block_wsz - offset);
  }

  mark_stack_push_range(stk,
                        Op_val(block) + i,
                        Op_val(block) + block_wsz);

  /* take credit for the work we skipped due to the optimisation.
     we will take credit for the header later as part of marking. */
  return i - offset;
}

/* This function shrinks the mark stack back to the MARK_STACK_INIT_SIZE size
   and is called at domain termination via caml_finish_marking. */
static void shrink_mark_stack (void)
{
  struct mark_stack* stk = Caml_state->mark_stack;
  uintnat init_stack_bsize = MARK_STACK_INIT_SIZE * sizeof(mark_entry);
  mark_entry* shrunk_stack;

  caml_gc_log ("Shrinking mark stack to %" CAML_PRIuNAT "k bytes\n",
               init_stack_bsize / 1024);

  shrunk_stack = (mark_entry*) caml_stat_resize_noexc ((char*) stk->stack,
                                              init_stack_bsize);
  if (shrunk_stack != NULL) {
    stk->stack = shrunk_stack;
    stk->size = MARK_STACK_INIT_SIZE;
  }else{
    caml_gc_log ("Mark stack shrinking failed");
  }
}

void caml_darken_cont(value cont);

/* Note [Marking lazy values]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~
   A block's tag and colour share its header word. Forcing a lazy value
   changes its tag while other domains may be marking it: Lazy_tag becomes
   Forcing_tag, which becomes Forward_tag on success or Lazy_tag again on an
   exception (camlinternalLazy.ml). Each change is a CAS on the header, in a
   retry loop, in obj_update_tag (obj.c); only a domain running alone uses
   a plain store.

   If a marker wrote the colour with a plain store of a header it had read
   earlier, it could write back the old tag and undo a concurrent change.
   A lost Lazy -> Forcing change would leave a Lazy block whose closure has
   already been replaced by (), which a second force would call; a lost
   Forcing -> Forward change would make every later force raise
   Lazy.Undefined. So for Lazy_tag and Forcing_tag headers mark_header uses
   a CAS, and if it fails, re-reads the header and retries with the new tag.
   The mutator's CAS, likewise, fails and retries if only the colour has
   changed. Neither update can be lost.

   For other tags no mutator writes the header of a block in the major heap,
   and markers racing on the same block write the same value, so a relaxed
   store is enough.

   Every marking path (do_some_marking, mark_slice_darken and caml_darken)
   goes through mark_header. Before #14816, caml_darken, used by the write
   barrier and for roots, still used a plain store.

   Marking never short-circuits Forward_tag blocks, as OCaml 4 did; only the
   minor GC (on young blocks, with the world stopped) and the ephemeron code,
   for keys (ephe_mark, caml_ephe_clean in weak.c), do. In marking it would
   be a write into a shared block, concurrent with the mutator.
*/

/* Mark a single block's header. Lifted from the various marking
 * functions to ensure the lazy logic is consistently correct.
 * Return the final header value (whose colour and tag may have
 * changed). */

Caml_inline header_t mark_header(value block, header_t hd, status marked)
{
  header_t marked_hd;
again:
  marked_hd = With_status_hd(hd, marked);
  if (Tag_hd(hd) == Lazy_tag || Tag_hd(hd) == Forcing_tag) {
    /* To avoid undoing a concurrent tag change by a domain forcing
     * this lazy block, we compare-and-swap */
    if (!atomic_compare_exchange_strong(Hp_atomic_val(block), &hd, marked_hd)) {
      hd = Hd_val(block);
      goto again;
    }
  } else {
    atomic_store_relaxed(Hp_atomic_val(block), marked_hd);
  }
  return marked_hd;
}

static void mark_slice_darken(struct mark_stack* stk, value child,
                              intnat* work)
{
  header_t chd;

  if (Is_markable(child)){

  /* This part of the code is duplicated in do_some_marking for performance
   * reasons.
   * Changes here should probably be reflected in do_some_marking. */
  /* Annotating an acquire barrier on the header because TSan does not see the
   * happens-before relationship established by address dependencies with
   * initializing writes in shared_heap.c allocation (#12894) */
    CAML_TSAN_ANNOTATE_HAPPENS_AFTER(Hp_val(child));
    chd = Hd_val(child);
    if (Tag_hd(chd) == Infix_tag) {
      child -= Infix_offset_hd(chd);
      chd = Hd_val(child);
    }
    CAMLassert(!Has_status_hd(chd, caml_global_heap_state.GARBAGE));
    if (Has_status_hd(chd, caml_global_heap_state.UNMARKED)){
      Caml_state->stat_blocks_marked++;
      if (Tag_hd(chd) == Cont_tag){
        caml_darken_cont(child);
        *work -= Wosize_hd(chd);
      } else {
        chd = mark_header(child, chd, caml_global_heap_state.MARKED);
        if(Scannable_hd(chd)) {
          *work -= mark_stack_push_block(stk, child);
        } else {
          *work -= Wosize_hd(chd);
        }
      }
    }
  }
}

Caml_noinline static intnat do_some_marking(struct mark_stack* stk,
                                            intnat budget) {
  prefetch_buffer_t pb = { .enqueued = 0, .dequeued = 0,
                           .waterline = PREFETCH_BUFFER_MIN };
  mark_entry me;
  /* These global values are cached in locals,
     so that they can be stored in registers */
  struct global_heap_state heap_state = caml_global_heap_state;
  uintnat blocks_marked = 0;

  while (1) {
    if (pb_above_waterline(&pb)) {
      /* Dequeue from prefetch buffer */
      value block = pb_pop(&pb);
      CAMLassert(Is_markable(block));

      /* This part of the code is a duplicate of mark_slice_darken for
       * performance reasons.
       * Changes here should probably be reflected here in mark_slice_darken.*/
      /* Annotating an acquire barrier on the header because TSan does not see
       * the happens-before relationship established by address dependencies
       * with initializing writes in shared_heap.c allocation (#12894) */
      CAML_TSAN_ANNOTATE_HAPPENS_AFTER(Hp_val(block));
      header_t hd = Hd_val(block);

      if (Tag_hd(hd) == Infix_tag) {
        block -= Infix_offset_hd(hd);
        hd = Hd_val(block);
      }

      CAMLassert(!Has_status_hd(hd, heap_state.GARBAGE));
      if (!Has_status_hd(hd, heap_state.UNMARKED)) {
        /* Already black, nothing to do */
        continue;
      }
      blocks_marked++;

      if (Tag_hd(hd) == Cont_tag) {
        caml_darken_cont(block);
        budget -= Whsize_hd(hd);
        continue;
      }
      hd = mark_header(block, hd, caml_global_heap_state.MARKED);
      budget--; /* header word */
      if (!Scannable_hd(hd)) {
        /* Nothing to scan here */
        budget -= Wosize_hd(hd);
        continue;
      }

      me.start = Op_val(block);
      me.end = me.start + Wosize_hd(hd);

      if (Tag_hd(hd) == Closure_tag) {
        uintnat env_offset = Start_env_closinfo(Closinfo_val(block));
        budget -= env_offset;
        me.start += env_offset;
      }
    }
    else if (budget <= 0 || stk->count == 0) {
      if (pb.waterline > 0) {
        /* Dequeue from pb even when close to empty, because
           we have nothing else to do */
        pb_drain_mode(&pb);
        continue;
      }
      else {
        /* Couldn't find work with pb in draining mode,
           so there's nothing to do */
        break;
      }
    }
    else {
      me = stk->stack[--stk->count];
    }

    value_ptr scan_end = me.end;
    if (scan_end - me.start > budget) {
      intnat scan_len = budget < 0 ? 0 : budget;
      scan_end = me.start + scan_len;
    }

    for (; me.start < scan_end; me.start++) {
      CAMLassert(budget >= 0);

      value child = volatile_load_uninstrumented(me.start);

      budget--;
      if (Is_markable(child)) {
        if (pb_full(&pb))
          break;
        prefetch_block(child);
        pb_push(&pb, child);
      }
    }

    if (me.start < me.end) {
      /* Didn't finish scanning this object, either because budget <= 0,
         or the prefetch buffer filled up. Leave the rest on the stack. */
      /* See Note [Mark stack]. */
      mark_stack_push_range(stk, me.start, me.end);
      caml_prefetchr((void*)(me.start + 1));

      if (pb_size(&pb) > PREFETCH_BUFFER_MIN) {
        /* We may have just discovered more work when we were about to run out.
           Reset waterline so that we try to refill the buffer again. */
        pb_fill_mode(&pb);
      }
    }
  }

  Caml_state->stat_blocks_marked += blocks_marked;
  CAMLassert(pb_size(&pb) == 0);
  return budget;
}

/* mark until the budget runs out or marking is done.

   if flag == MARK_NO_FINISH, then the caller promises that mark will be
   called again within the same GC slice, in MARK_DEFAULT mode, with a nonzero
   budget. You can use [mark_finish()] which will use a budget of 1.

   This allows the MARK_NO_FINISH call to skip the end-of-marking work
   (setting marking_done and advancing the ephemeron round), since it will be
   handled by the next MARK_DEFAULT call. */
static intnat mark(intnat budget, enum mark_flag flag) {
  caml_domain_state *domain_state = Caml_state;
  CAMLassert(caml_marking_started());
  while (budget > 0 && !domain_state->marking_done) {
    budget = do_some_marking(domain_state->mark_stack, budget);
    if (budget > 0) {
      struct mark_stack* mstk = domain_state->mark_stack;
      addrmap_iterator it = mstk->compressed_stack_iter;
      if (caml_addrmap_iter_ok(&mstk->compressed_stack, it)) {
        uintnat chunk = caml_addrmap_iter_key(&mstk->compressed_stack, it);
        uintnat bitset = caml_addrmap_iter_value(&mstk->compressed_stack, it);

        /* NB: must update the iterator here, as possible that
           mark_slice_darken could lead to the mark stack being pruned
           and invalidation of the iterator */
        mstk->compressed_stack_iter =
                      caml_addrmap_next(&mstk->compressed_stack, it);

        for(int ofs=0; ofs<BITS_PER_WORD; ofs++) {
          if(bitset & ((uintnat)1 << ofs)) {
            value_ptr p = chunk_and_offset_to_ptr(chunk, ofs);
            mark_slice_darken(domain_state->mark_stack, *p, &budget);
          }
        }
      } else if (flag == MARK_NO_FINISH) {
        break;
      } else {
        domain_state->marking_done = 1;
        /* If we are the last domain with marking work left,
           it means that everyone is now done with marking,
           and we should ask for a new round of ephemeron marking.
           See Note [Termination detection].

           We must do this check _before_ decrementing
           [num_domains_to_mark], otherwise other domains could
           observe a state where all marking is done and the round has
           not been incremented, and move to the next phase.
        */
        uintnat domains_still_marking =
          caml_atomic_counter_value(&num_domains_to_mark);
        do {
          if (domains_still_marking == 1) {
            /* We wait until all domains are done with their marking
               work to ask for a new round of ephemeron marking, to
               avoid useless rounds that would start with incomplete
               marking information, and have to be followed by more runs
               as more domains finish marking. */
            /* See Note [Ephemeron marking rounds] in weak.h. */
            ephe_next_round ();
          }
          /* [compare_exchange_strong] will succeed if
             [num_domains_to_mark] is unchanged, and otherwise update
             [domains_still_marking] to its new value. */
        } while (!atomic_compare_exchange_strong(
                   &num_domains_to_mark,
                   &domains_still_marking,
                   domains_still_marking - 1));
      }
    }
  }
  return budget;
}

static scanning_action_flags darken_scanning_flags = 0;

/* See Note [Continuation marking] in fiber.c. */
void caml_darken_cont(value cont)
{
  CAMLassert(Is_block(cont));
  CAMLassert(!Is_young(cont));
  CAMLassert(Tag_val(cont) == Cont_tag);
  {
    SPIN_WAIT {
      header_t hd = atomic_load_relaxed(Hp_atomic_val(cont));
      CAMLassert(!Has_status_hd(hd, caml_global_heap_state.GARBAGE));
      if (Has_status_hd(hd, caml_global_heap_state.MARKED)) {
        /* Perform an acquire load to synchronize with the marking domain */
        hd = atomic_load_acquire(Hp_atomic_val(cont));
        if (Has_status_hd(hd, caml_global_heap_state.MARKED))
          break;
      }
      if (Has_status_hd(hd, caml_global_heap_state.UNMARKED) &&
          atomic_compare_exchange_strong(
              Hp_atomic_val(cont), &hd,
              With_status_hd(hd, NOT_MARKABLE))) {
        value stk = Field(cont, 0);
        if (Ptr_val(stk) != NULL)
          caml_scan_stack(&caml_darken, darken_scanning_flags, Caml_state,
                          Ptr_val(stk), 0);
        atomic_store_release(Hp_atomic_val(cont),
                             With_status_hd(hd, caml_global_heap_state.MARKED));
        Caml_state->mark_work_done_between_slices += Whsize_hd(hd);
      }
    }
  }
}

void caml_darken(void* state, value v, volatile value* ignored) {
  header_t hd;
  if (!Is_markable (v)) return; /* foreign stack, at least */

  CAMLassert(caml_marking_started());
  hd = Hd_val(v);
  if (Tag_hd(hd) == Infix_tag) {
    v -= Infix_offset_hd(hd);
    hd = Hd_val(v);
  }
  if (Has_status_hd(hd, caml_global_heap_state.UNMARKED)) {
    caml_domain_state* domain_state = (caml_domain_state*)state;
    if (domain_state->marking_done) {
      /* See Note [Termination detection]. */
      (void)caml_atomic_counter_incr(&num_domains_to_mark);
      domain_state->marking_done = 0;
    }
    if (Tag_hd(hd) == Cont_tag) {
      caml_darken_cont(v);
    } else {
      hd = mark_header(v, hd, caml_global_heap_state.MARKED);
      if (Scannable_hd(hd)) {
        mark_stack_push_block(domain_state->mark_stack, v);
        Caml_state->mark_work_done_between_slices += 1; /* just the header */
      } else {
        Caml_state->mark_work_done_between_slices += Whsize_hd(hd);
      }
    }
  }
}

/*******************************************************************************
 * Major GC cycle
 ******************************************************************************/

/* True when some domain wants to enter Phase_sweep_and_mark_main */
/* See Note [Major GC phases and mark delay] in major_gc.h. */
atomic_uintnat caml_gc_mark_phase_requested;

static void request_mark_phase (void)
{
  if (caml_gc_phase == Phase_sweep_main &&
      atomic_load_relaxed(&caml_gc_mark_phase_requested) == 0)
    atomic_store_release(&caml_gc_mark_phase_requested, 1);
}

/* Note [Roots at the start of marking]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   Marking starts inside a STW minor collection, after promotion, when every
   minor heap is empty (see Note [Major GC phases and mark delay] in
   major_gc.h). The major GC never traces young blocks (caml_darken ignores
   them), so the snapshot must be taken when there are none: the roots and
   the major heap then account for everything reachable.

   caml_mark_roots_stw does, on every domain:
   1. In a barrier, the last domain sets Phase_sweep_and_mark_main (from now
      on, allocation is MARKED and the darkening sites are active), resets
      global_roots_status and prepares ephemeron marking.
   2. prepare_for_ephe_marking moves the domain's live ephemerons to its todo
      list, and adopt_orphaned_work takes in orphaned ephemerons and
      finalisers, which may hold roots. Adoption is not done inside the
      barrier: a terminating domain does not adopt, so every domain tries.
   3. The first domain to CAS global_roots_status from WAITING to MARKING
      darkens the global roots (caml_scan_global_roots): roots registered
      with caml_register_*global_root and, in native code, the static data of
      the program's modules.
   4. Each domain darkens its own local roots (caml_do_roots: C local roots,
      the current stack and saved registers, the systhreads hook, finaliser
      functions and pending finalisation items) and its statmemprof roots.
   5. Each domain waits, doing opportunistic slices, until global_roots_status
      is MARKED.
   Darkening a root marks the block and pushes its fields on the mark stack;
   the rest is ordinary incremental marking.

   Roots must be scanned before their owners resume, because no root is
   protected by the deletion barrier. A stack slot, register or C local can
   be overwritten at will, and so can a registered global root
   (caml_modify_generational_global_root does not darken the old value). If
   a root's old value was not darkened first, a block in the snapshot could
   be moved into an already-scanned place and never be marked. Local roots
   are changed only by their own domain, so each domain may leave as soon as
   it has scanned its own (step 4). Global roots can be changed by any
   domain, so no domain leaves until they have all been darkened (step 5).
   Global roots are therefore not marked incrementally, unlike in the paper.

   Other fibers' stacks are not roots. A suspended fiber is reachable only
   through its continuation, a heap block (Cont_tag) whose stack is scanned
   when the block is marked, and a continuation is darkened before it is
   resumed. See Note [Continuation marking] in fiber.c.

   (W1) Values registered with Gc.finalise or Gc.finalise_last are not
        roots (caml_do_roots is called with do_final_val = 0): finding out
        whether they are otherwise reachable is the point. See Note
        [Finalisers and GC phases] in finalise.c.
   (W2) The STW section at the end of a cycle no longer marks roots; it did
        before mark delay (#13580), as in the paper's cycleHeap.
*/

void caml_mark_roots_stw (int participant_count,
                          caml_domain_state** barrier_participants)
{
  if (caml_gc_phase != Phase_sweep_main)
    return;

  static atomic_uintnat global_roots_status;
  /* The above atomic has one of the following values */
  enum {
    WAITING, /* The global roots have not yet been marked */
    MARKING, /* One domain is marking the global roots */
    MARKED   /* All global roots have been marked */
  };

  /* Synchronise and change the phase */
  Caml_global_barrier_if_final(participant_count) {
    caml_gc_phase = Phase_sweep_and_mark_main;
    caml_gc_log ("work_counter: %" CAML_PRIuNAT " at root marking",
                 work_counter);
    atomic_store_relaxed(&global_roots_status, WAITING);

    latest_sweep_allocs = diffmod (work_counter, work_counter_at_sweep_start);

    global_prepare_for_ephe_marking(participant_count);
  }

  caml_domain_state* domain = Caml_state;

  prepare_for_ephe_marking(domain);

  /* Orphaned work may contain roots so we adopt them first.

     Note: we do not adopt inside the barrier because terminating
     domains do not adopt, so we must try to adopt on each domain to
     ensure that at least one does.

     Note: we adopt after [prepare_for_ephe_marking] so that the adoption
     code observes the ephe-marking state correctly set up, same as when
     it is called from a major slice.
  */
  adopt_orphaned_work();

  CAML_EV_BEGIN(EV_MAJOR_MARK_ROOTS);
  {
    uintnat work_status = WAITING; /* Temporary for compare-and-swap */
    /* The domain which does the compare-and-swap then marks the
     * global roots.
     * Ambitious TODO: make global root marking incremental, parallel,
     * and concurrent. */
    if (atomic_load_relaxed(&global_roots_status) == WAITING &&
        atomic_compare_exchange_strong(&global_roots_status,
                                       &work_status, MARKING)) {
      caml_scan_global_roots(&caml_darken, domain);
      atomic_store_release(&global_roots_status, MARKED);
    }
  }
  /* Locals, C locals, systhreads & finalisers */
  caml_do_roots (&caml_darken, darken_scanning_flags, domain, domain, 0);
  CAML_EV_END(EV_MAJOR_MARK_ROOTS);

  CAML_EV_BEGIN(EV_MAJOR_MEMPROF_ROOTS);
  caml_memprof_scan_roots(caml_darken, darken_scanning_flags, domain,
                          domain, false);
  CAML_EV_END(EV_MAJOR_MEMPROF_ROOTS);

  caml_gc_log("Marking started, %ld entries on mark stack",
              (long)domain->mark_stack->count);

  /* Wait until global roots are marked before leaving the slice,
     using the time to do some opportunistic work. Mutators can alter
     the set of global roots, so they should not run while global
     roots are being marked. But a domain's local roots can only be
     changed by that domain, so it's OK for other domains to leave the
     STW. */

  if (atomic_load_acquire(&global_roots_status) != MARKED) {
    CAML_EV_BEGIN(EV_MAJOR_MARK_OPPORTUNISTIC);
    SPIN_WAIT {
      caml_opportunistic_major_collection_slice(1000);
      if (atomic_load_acquire(&global_roots_status) == MARKED)
        break;
    }
    CAML_EV_END(EV_MAJOR_MARK_OPPORTUNISTIC);
  }
}

/* Note [Colours and colour rotation]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   The two colour bits of a header (HEADER_COLOR_MASK in mlvalues.h) take
   one of four values. NOT_MARKABLE (3 << HEADER_COLOR_SHIFT) is fixed. It
   marks static and out-of-heap blocks, free slots in pools
   (POOL_FREE_HEADER) and, briefly, a continuation whose stack is being
   scanned (caml_darken_cont). The other three values play the roles MARKED,
   UNMARKED and GARBAGE, as given by caml_global_heap_state (shared_heap.h).
   That structure is written only by the last domain in a barrier and is read
   without synchronisation everywhere else.

   During a cycle:
   - marking turns UNMARKED into MARKED and never touches GARBAGE;
   - sweeping turns GARBAGE into free slots and never touches UNMARKED or
     MARKED blocks.
   The two sets are disjoint, so a sweeper and a marker may work on headers
   in the same pool at once: "is it GARBAGE?" has the same answer before and
   after a concurrent mark. Markers assert that they never see GARBAGE: a
   GARBAGE block was unreachable at the previous cycle's snapshot, so no
   reachable block points to it. There is therefore no need for a phase
   change between marking and sweeping: sweeping in cycle N frees what cycle
   N-1 found dead, while marking in cycle N decides what cycle N+1 frees.

   At the end of the cycle cycle_major_heap_from_stw_single calls
   caml_cycle_heap_from_stw_single (shared_heap.c), which rotates the roles:

       role      holds at end of cycle      becomes
       MARKED    survivors and new blocks   UNMARKED  (to be proved live)
       UNMARKED  unreachable blocks         GARBAGE   (to be swept)
       GARBAGE   nothing (all swept)        MARKED

   This relabels the whole heap in O(1) time, and is correct only if
   (a) no GARBAGE block is left, otherwise dead blocks would turn MARKED,
   i.e. "live", and (b) no reachable block is UNMARKED, otherwise it would
   turn GARBAGE and be freed while still in use. (a) holds because the
   cycle cannot reach its last phase until num_domains_to_sweep is 0, and
   (b) because marking has terminated; see Note [Termination detection].

   New blocks take the colour caml_allocation_status() (shared_heap.h):
   UNMARKED before marking starts, MARKED after. See Note [Major GC phases
   and mark delay] in major_gc.h.
*/

static void cycle_major_heap_from_stw_single(
  caml_domain_state* domain,
  uintnat num_domains_in_stw)
{
  /* Cycle major heap */
  /* FIXME: delete caml_cycle_heap_from_stw_single
     and have per-domain copies of the data? */
  caml_cycle_heap_from_stw_single();
  caml_gc_log("GC cycle %" CAML_PRIuNAT " completed (heap cycled)",
              caml_major_cycles_completed);

  caml_major_cycles_completed++;
  CAML_GC_MESSAGE(SLICESIZE, "Starting major GC cycle\n");

  if (atomic_load_relaxed(&caml_verb_gc) & CAML_GC_MSG_STATS) {
    struct gc_stats s;
    intnat heap_words, not_garbage_words, swept_words;

    caml_compute_gc_stats(&s);
    heap_words = s.heap_stats.pool_words + s.heap_stats.large_words;
    not_garbage_words = s.heap_stats.pool_live_words
      + s.heap_stats.large_words;
    swept_words = domain->swept_words;
    caml_gc_log ("heap_words: %" CAML_PRIdNAT " "
                 "not_garbage_words %" CAML_PRIdNAT " "
                 "swept_words %" CAML_PRIdNAT,
                 heap_words, not_garbage_words, swept_words);

    static struct {
      intnat heap_words;
      intnat not_garbage_words;
    } last_cycle = {0, 0};

    if (last_cycle.heap_words != 0) {
      /* At the end of a major cycle, no object has colour MARKED.

         [not_garbage_words] counts all objects which are UNMARKED.
         Importantly, this includes both live objects and objects which are
         unreachable in the current cycle (i.e, garbage). But we don't get
         to know which objects are garbage until the end of the next cycle.

         live_words@N = not_garbage_words@N - swept_words@N+1

         space_overhead@N =
         100.0 * (heap_words@N - live_words@N) / live_words@N
      */
      intnat live_words = last_cycle.not_garbage_words - swept_words;
      double space_overhead = 100.0 * (double)(last_cycle.heap_words
                                               - live_words) / live_words;

      caml_gc_log("Previous cycle's space_overhead: %lf", space_overhead);
    }
    last_cycle.heap_words = heap_words;
    last_cycle.not_garbage_words = not_garbage_words;
  }

  domain->swept_words = 0;

  caml_atomic_counter_init(&num_domains_to_sweep, num_domains_in_stw);
  caml_atomic_counter_init(&num_domains_to_mark, num_domains_in_stw);

  caml_gc_phase = Phase_sweep_main;
  work_counter_at_sweep_start = work_counter;
  caml_gc_log ("work_counter: %" CAML_PRIuNAT " at start of sweep",
               work_counter_at_sweep_start);
  work_counter_min_before_mark = work_counter + caml_small_heap_limit;
  atomic_store(&caml_gc_mark_phase_requested, 0);

  caml_atomic_counter_init(&num_domains_to_final_update_first,
                           num_domains_in_stw);
  caml_atomic_counter_init(&num_domains_to_final_update_last,
                           num_domains_in_stw);

  caml_code_fragment_cleanup_from_stw_single();
}

struct cycle_callback_params {
  int force_compaction;
};

static atomic_bool can_cycle_all_domains;

/* Note [Ending a major cycle]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~
   A domain that sees is_complete_last_phase() at the end of a
   non-opportunistic slice (Phase_sweep_ephe, all ephemerons swept, all
   finalise-last values found, no orphaned work) runs
   stw_try_cycle_all_domains on all domains. It retries until either the
   cycle count changes (this or another domain ended the cycle) or the
   phase is no longer complete. In the STW section every domain does:

   1. Barrier: the last domain to arrive re-evaluates is_complete_last_phase
      into can_cycle_all_domains. If it is false, every domain returns. See
      Note [Termination detection].
   2. caml_memprof_after_major_gc: update statmemprof's tables.
   3. Empty the minor heap: a full STW minor collection, with no major slice.
      Promoted blocks are still MARKED (the phase is Phase_sweep_ephe), so
      they survive the rotation as UNMARKED. Afterwards no young block
      exists.
   4. Barrier; the last domain runs cycle_major_heap_from_stw_single. It
      rotates the colours (see Note [Colours and colour rotation]), counts
      the cycle in caml_major_cycles_completed, resets num_domains_to_sweep,
      num_domains_to_mark and the final-update counters to the number of
      domains in the STW section, sets Phase_sweep_main, records
      work_counter_at_sweep_start and sets work_counter_min_before_mark (see
      Note [Major GC pacing]), clears caml_gc_mark_phase_requested, and frees
      code fragments that were waiting for the end of a cycle.
   5. With OCAMLRUNPARAM=V=1, caml_verify_heap_from_stw checks that every
      block reachable from this domain's roots and the global roots is now
      UNMARKED; then a barrier.
   6. caml_cycle_heap: this domain's pools and large blocks go back on its
      unswept lists for the new cycle; the first domain to get here also
      adopts orphaned heaps (see Note [Orphaned pools] in shared_heap.c).
   7. If Gc.compact asked for it, compact the heap (see Note [Compaction] in
      shared_heap.c).
   8. Sample statistics; reset this domain's sweeping_done, marking_done and
      final_info->updated_first/updated_last.
   9. A last barrier, so that no mutator resumes before every domain has
      finished the steps above.

   No marking happens here: roots are darkened later, when marking starts.
   See Note [Roots at the start of marking].

   (W1) params is copied first, because the domain that requested the STW
        section may leave it early, and params lives on its stack.
   (W2) A forced cycle (stw_finish_major_cycle) is already in a STW section,
        so major_collection_slice calls stw_try_cycle_all_domains directly
        (barrier_participants != NULL) instead of requesting a new one.
*/

static void stw_try_cycle_all_domains(
  caml_domain_state* domain, void* args,
  int participating_count,
  caml_domain_state** participating)
{
  /* We copy params because the stw leader may leave early. No barrier needed
     because there's one in the minor gc and after. */
  struct cycle_callback_params params = *((struct cycle_callback_params*)args);

  /* It is possible that a domain invalidated the end-of-phase
     condition while we were waiting for the STW section to start.
     In this case we return immediately without actually ending the cycle. */
  Caml_global_barrier_if_final(participating_count) {
    /* We check [is_complete_last_phase] from within the STW section.
       Otherwise a domain could make the last phase incomplete before joining
       the STW section, invalidating the previous checks of other domains.

       We check inside a barrier. Otherwise a domain could see an incomplete
       phase, leave the STW section, and then make the last phase
       complete. This would result in inconsistent behaviors with respects to
       domains that have not reached the check yet -- some domains would exit
       and some would stay and complete the cycle, which is incorrect. */
    can_cycle_all_domains = is_complete_last_phase();
  }
  if (!can_cycle_all_domains) return;

  /* TODO: Not clear this memprof work is really part of the "cycle"
   * operation. It's more like ephemeron-cleaning really. An earlier
   * version had a separate callback for this, but resulted in
   * failures because using caml_try_run_on_all_domains() on it would
   * mysteriously put all domains back into mark/sweep.
   */
  CAML_EV_BEGIN(EV_MAJOR_MEMPROF_CLEAN);
  /* See Note [Memprof tracked blocks are weak] in memprof.c. */
  caml_memprof_after_major_gc(domain);
  CAML_EV_END(EV_MAJOR_MEMPROF_CLEAN);

  CAML_EV_BEGIN(EV_MAJOR_GC_CYCLE_DOMAINS);

  CAMLassert(domain == Caml_state);
  CAMLassert(caml_atomic_counter_value(&ephe_round_info.num_domains_todo) ==
             caml_atomic_counter_value(&ephe_round_info.num_domains_done));
  CAMLassert(caml_atomic_counter_value(&num_domains_to_mark) == 0);
  CAMLassert(caml_atomic_counter_value(&num_domains_to_sweep) == 0);

  caml_empty_minor_heap_no_major_slice_from_stw
                        (domain, (void*)0, participating_count, participating);

  CAML_EV_BEGIN(EV_MAJOR_GC_STW);
  Caml_global_barrier_if_final(participating_count) {
    cycle_major_heap_from_stw_single(domain, (uintnat) participating_count);
  }

  /* If the heap is to be verified, do it before the domains continue
     running OCaml code. */
  if (caml_params->verify_heap) {
    caml_verify_heap_from_stw(domain);
    caml_gc_log("Heap verified");
    /* This global barrier avoids races between the verify_heap code
       and the rest of the STW critical section, for example compaction,
       which moves blocks. */
    caml_global_barrier(participating_count);
  }

  caml_cycle_heap(domain->shared_heap);

  /* Compact here if requested (or, in some future version, if the heap overhead
      is too high). */
  if (params.force_compaction) {
    caml_compact_heap(domain, participating_count, participating);
  }

  /* Update GC stats (as these could have significantly changed if there was a
      compaction) */
  caml_collect_gc_stats_sample_stw(domain);

  /* Collect domain-local stats to emit to runtime events */
  struct heap_stats local_stats;
  caml_collect_heap_stats_sample(Caml_state->shared_heap, &local_stats);

  CAML_EV_COUNTER(EV_C_MAJOR_HEAP_POOL_WORDS,
                  (uintnat)local_stats.pool_words);
  CAML_EV_COUNTER(EV_C_MAJOR_HEAP_POOL_LIVE_WORDS,
                  (uintnat)local_stats.pool_live_words);
  CAML_EV_COUNTER(EV_C_MAJOR_HEAP_LARGE_WORDS,
                  (uintnat)local_stats.large_words);
  CAML_EV_COUNTER(EV_C_MAJOR_HEAP_POOL_FRAG_WORDS,
                  (uintnat)(local_stats.pool_frag_words));
  CAML_EV_COUNTER(EV_C_MAJOR_HEAP_POOL_LIVE_BLOCKS,
                  (uintnat)local_stats.pool_live_blocks);
  CAML_EV_COUNTER(EV_C_MAJOR_HEAP_LARGE_BLOCKS,
                  (uintnat)local_stats.large_blocks);

  domain->sweeping_done = 0;
  domain->marking_done = 0;

  /* Finalisers */
  domain->final_info->updated_first = 0;
  domain->final_info->updated_last = 0;

  /* Ensure that no mutator resumes before every domain has finished the
     steps above. (This barrier used to protect the marking of global roots,
     which happened here before mark delay; global roots are now marked in
     [caml_mark_roots_stw].) */
  caml_global_barrier(participating_count);

  /* Someone should flush the allocation stats we gathered during the cycle */
  if( participating[0] == domain ) {
    CAML_EV_ALLOC_FLUSH();
  }

  CAML_EV_END(EV_MAJOR_GC_STW);
  CAML_EV_END(EV_MAJOR_GC_CYCLE_DOMAINS);
}

/*******************************************************************************
 * Major GC phases
 ******************************************************************************/

/* See Note [Termination detection]. */
static bool is_complete_phase_sweep_and_mark_main (void)
{
  return
    /* Marking is done */
    caml_gc_phase == Phase_sweep_and_mark_main &&
    caml_atomic_counter_value (&num_domains_to_sweep) == 0 &&
    caml_atomic_counter_value (&num_domains_to_mark) == 0 &&

    /* No domains are orphaning finalisers. */
    caml_atomic_counter_value (&num_domains_orphaning_finalisers) == 0 &&

    /* Ephemeron marking is done */
    caml_atomic_counter_value(&ephe_round_info.num_domains_todo) ==
    caml_atomic_counter_value(&ephe_round_info.num_domains_done) &&

    /* All orphaned ephemerons have been adopted */
    no_orphaned_work();
}

static bool is_complete_phase_mark_final (void)
{
  return
    /* updated finalise first values */
    caml_gc_phase == Phase_mark_final &&
    caml_atomic_counter_value(&num_domains_to_final_update_first) == 0 &&

    /* Marking is done */
    caml_atomic_counter_value(&num_domains_to_mark) == 0 &&

    /* Ephemeron marking is done */
    caml_atomic_counter_value(&ephe_round_info.num_domains_todo) ==
    caml_atomic_counter_value(&ephe_round_info.num_domains_done) &&

    /* All orphaned ephemerons have been adopted */
    no_orphaned_work();
}

static bool is_complete_phase_sweep_ephe (void)
{
  return
    /* All domains have swept their ephemerons */
    caml_gc_phase == Phase_sweep_ephe &&
    caml_atomic_counter_value(&num_domains_to_ephe_sweep) == 0 &&

    /* All domains have updated finalise last values */
    caml_atomic_counter_value(&num_domains_to_final_update_last) == 0 &&

    /* All orphaned structures have been adopted */
    no_orphaned_work();
}

static void stw_try_complete_gc_phase(
  caml_domain_state* domain, void* unused,
  int participant_count,
  caml_domain_state** participating)
{
  CAML_EV_BEGIN(EV_MAJOR_GC_PHASE_CHANGE);

  Caml_global_barrier_if_final(participant_count) {
    if (is_complete_phase_sweep_and_mark_main()) {
      caml_gc_phase = Phase_mark_final;
    } else if (is_complete_phase_mark_final()) {
      caml_gc_phase = Phase_sweep_ephe;
      global_prepare_for_ephe_sweeping(participant_count);
    }
  }

  if (caml_gc_phase == Phase_sweep_ephe) {
    prepare_for_ephe_sweeping(domain);
  }

  CAML_EV_END(EV_MAJOR_GC_PHASE_CHANGE);
}

/*******************************************************************************
 * Major GC slices
 ******************************************************************************/

intnat caml_opportunistic_major_work_available (caml_domain_state* domain_state)
{
  return !domain_state->sweeping_done ||
    (caml_marking_started() && !domain_state->marking_done);
}

static char collection_slice_mode_char(collection_slice_mode mode)
{
  switch(mode) {
    case Slice_uninterruptible:
      return 'u';
    case Slice_interruptible:
      return 'i';
    case Slice_opportunistic:
      return 'o';
    default:
      return ' ';
  }
}

static void major_collection_slice(intnat howmuch,
                                   int participant_count,
                                   caml_domain_state** barrier_participants,
                                   collection_slice_mode mode,
                                   int force_compaction)
{
  caml_domain_state* domain_state = Caml_state;
  intnat sweep_work = 0, mark_work = 0;
  intnat ephe_mark_work = 0, ephe_sweep_work = 0;
  uintnat blocks_marked_before = domain_state->stat_blocks_marked;
  uintnat saved_ephe_round;
  uintnat saved_major_cycle = caml_major_cycles_completed;
  intnat budget;

  /* Opportunistic slices may run concurrently with gc phase updates. */
  int may_access_gc_phase = (mode != Slice_opportunistic);

  int log_events = mode != Slice_opportunistic ||
                   (atomic_load_relaxed(&caml_verb_gc) &
                    CAML_GC_MSG_SLICESIZE);

  update_major_slice_work(howmuch, may_access_gc_phase, log_events);

  /* When a full slice of major GC work is done,
     or the slice is interrupted (in mode Slice_interruptible),
     get_major_slice_work(mode) will return a budget <= 0 */

  /* shortcut out if there is no opportunistic work to be done
   * NB: needed particularly to avoid caml_ev spam when polling */
  if (mode == Slice_opportunistic &&
      !caml_opportunistic_major_work_available(domain_state)) {
    commit_major_slice_work (0);
    return;
  }

  if (log_events) CAML_EV_BEGIN(EV_MAJOR_SLICE);
  call_timing_hook(&caml_major_slice_begin_hook);

  adopt_orphaned_work();

  if (!domain_state->sweeping_done) {
    if (log_events) CAML_EV_BEGIN(EV_MAJOR_SWEEP);

    while (!domain_state->sweeping_done &&
           (budget = get_major_slice_work(mode)) > 0) {
      /* See Note [Pool lists and sweeping] in shared_heap.c. */
      intnat left = caml_sweep(domain_state->shared_heap, budget);
      intnat work_done = budget - left;

      sweep_work += work_done;
      commit_major_slice_work (work_done);
      if (work_done == 0) {
        domain_state->sweeping_done = 1;
        (void)caml_atomic_counter_decr(&num_domains_to_sweep);
      }
    }

    if (log_events) CAML_EV_END(EV_MAJOR_SWEEP);
  }

  if (domain_state->sweeping_done && !caml_marking_started()) {
    /* See Note [Major GC phases and mark delay] in major_gc.h. */
    /* We do not immediately trigger a minor GC, but instead wait for
     * the next one to happen normally. This gives some chance that
     * other domains will finish sweeping as well.
     * TODO: consider sharing sweep work between domains. */
    /* TODO: this code doesn't play well with the overlap between
       sweeping and marking (when a domain finishes its sweeping work
       long before another). We need to do load-balancing on the
       sweep work to have all domains switch to Idle (and then Mark)
       at the same time. (Needed for performance, not for safety.)
     */
    intnat idle = diffmod (work_counter_min_before_mark, work_counter);
    /* Idle work consumes slice budget, so explicit slices make
       progress */
    intnat idle_work = 0;
    while (idle > 0) {
      intnat todo = min2 (get_major_slice_work(mode), idle);
      if (todo <= 0) break;
      commit_major_slice_work (todo);
      idle_work += todo;
      idle = diffmod (work_counter_min_before_mark, work_counter);
    }
    if (idle_work > 0) {
      caml_gc_log("Idle phase: %" CAML_PRIdNAT "%s", idle_work,
                  idle <= 0 ? " [finished]" : "");
    }
    if (idle <= 0) {
      /* Idle phase is finished (or never existed), we should start marking. */
      request_mark_phase();
      /* Marking begins at the next minor GC. Request one if we did no
         sweep work in this slice, so non-allocating programs still
         make progress. */
      if (sweep_work == 0) caml_request_minor_gc ();
    }
  }

mark_again:
  /* We adopt a second time here so that if a domain goes back to
     marking several times, it has a chance to adopt on each
     iteration. */
  adopt_orphaned_work();

  if (caml_marking_started() &&
      !domain_state->marking_done &&
      get_major_slice_work(mode) > 0) {
    if (log_events) CAML_EV_BEGIN(EV_MAJOR_MARK);

    while (!domain_state->marking_done &&
           (budget = get_major_slice_work(mode)) > 0) {
      intnat left = mark(budget, MARK_DEFAULT);
      intnat work_done = budget - left;
      /* It is possible to call caml_darken directly during marking,
         if we e.g. discover a continuation and mark its stack.
         This work should count towards this slice */
      work_done += mark_work_done_between_slices();

      mark_work += work_done;
      commit_major_slice_work(work_done);
    }

    if (log_events) CAML_EV_END(EV_MAJOR_MARK);
  }

  if (mode != Slice_opportunistic && caml_marking_started()) {
    /* Finalisers */

    /* TODO: various improvement work here:
     * - updating finalisers should be made incremental;
     * - we should measure and account for the work of it against work meters.
     * - but until it is made incremental, don't gate it on available work.
     *   because we have to do it (and therefore advance the phase) in domains
     *   which don't allocate. */

    /* See Note [Finalisers and GC phases] in finalise.c. */
    if (caml_gc_phase == Phase_mark_final &&
        caml_final_update_first(domain_state)) {
      /* This domain has updated finalise first values */
      (void)caml_atomic_counter_decr(&num_domains_to_final_update_first);
      if (!domain_state->marking_done &&
          get_major_slice_work(mode) > 0)
        goto mark_again;
    }

    /* TODO finaliser improvement work as listed above. */

    if (caml_gc_phase == Phase_sweep_ephe &&
        caml_final_update_last(domain_state)) {
      /* This domain has updated finalise last values */
      (void)caml_atomic_counter_decr(&num_domains_to_final_update_last);
      /* Updating last cannot cause any marking */
    }

    /* Ephemerons */
    if (caml_ephe_marking_ongoing()) {
      /* Ephemeron Marking */
      saved_ephe_round = caml_atomic_counter_value(&ephe_round_info.round);
      if (domain_state->ephe_info->todo != (value) NULL &&
          saved_ephe_round > domain_state->ephe_info->round &&
          get_major_slice_work(mode) > 0) {
        CAML_EV_BEGIN(EV_MAJOR_EPHE_MARK);

        int ephe_completed_marking = 0;
        while (domain_state->ephe_info->todo != (value) NULL &&
               saved_ephe_round > domain_state->ephe_info->round &&
               (budget = get_major_slice_work(mode)) > 0) {
          intnat left = ephe_mark(budget, saved_ephe_round, EPHE_MARK_DEFAULT);
          intnat work_done = budget - left;
          work_done += mark_work_done_between_slices();
          ephe_mark_work += work_done;
          commit_major_slice_work (work_done);

          // FIXME: Can we delete this?
          if (left > 0) {
            ephe_completed_marking = 1;
            break;
          }
        }

        CAML_EV_END(EV_MAJOR_EPHE_MARK);

        if (domain_state->ephe_info->todo == (value)NULL) {
          ephe_todo_list_emptied (domain_state);
        }

        if (ephe_completed_marking) {
          if (!domain_state->marking_done)
            goto mark_again;
          else
            record_ephe_marking_done(domain_state, saved_ephe_round);
        }
      }
    }

    if (caml_gc_phase == Phase_sweep_ephe) {
      /* Ephemeron Sweeping */

      if (domain_state->ephe_info->todo != 0) {
        /* Sweep the ephemeron todo list */
        CAML_EV_BEGIN(EV_MAJOR_EPHE_SWEEP);

        while (domain_state->ephe_info->todo != 0 &&
               (budget = get_major_slice_work(mode)) > 0) {
          intnat left = ephe_sweep(domain_state, budget);
          intnat work_done = budget - left;
          ephe_sweep_work += work_done;
          commit_major_slice_work(work_done);
        }

        CAML_EV_END(EV_MAJOR_EPHE_SWEEP);
        if (domain_state->ephe_info->todo == 0) {
          (void)caml_atomic_counter_decr(&num_domains_to_ephe_sweep);
        }
      }
    }

    /* Complete GC phase */

    /* TODO: move this outside the containing if so that it's possible
     * in opportunistic slices? */
    if (is_complete_phase_sweep_and_mark_main() ||
        is_complete_phase_mark_final ()) {
      CAMLassert (caml_gc_phase != Phase_sweep_ephe);
      if (barrier_participants) {
        stw_try_complete_gc_phase(
          domain_state,
          (void*)0,
          participant_count,
          barrier_participants);
      } else {
        caml_try_run_on_all_domains (&stw_try_complete_gc_phase, 0, 0);
      }
      if (get_major_slice_work(mode) > 0) goto mark_again;
    }
  }

  call_timing_hook(&caml_major_slice_end_hook);
  if (log_events) {
    if (sweep_work > 0) {
      CAML_EV_COUNTER(EV_C_MAJOR_SLICE_SWEEP_WORK, sweep_work);
    }
    if (mark_work > 0) {
      CAML_EV_COUNTER(EV_C_MAJOR_SLICE_MARK_WORK, mark_work);
    }
    if (ephe_mark_work > 0) {
      CAML_EV_COUNTER(EV_C_MAJOR_SLICE_EPHE_MARK_WORK, ephe_mark_work);
    }
    if (ephe_sweep_work > 0) {
      CAML_EV_COUNTER(EV_C_MAJOR_SLICE_EPHE_SWEEP_WORK, ephe_sweep_work);
    }
    CAML_EV_END(EV_MAJOR_SLICE);
  }

  caml_gc_log("Major slice [%c%c%c]: %" CAML_PRIdNAT " sweep, "
              "% " CAML_PRIdNAT " mark (%" CAML_PRIuNAT " blocks)",
              collection_slice_mode_char(mode),
              !caml_incoming_interrupts_queued() ? '.' : '*',
              caml_gc_phase_char(may_access_gc_phase),
              sweep_work, mark_work,
              domain_state->stat_blocks_marked - blocks_marked_before);

  if (mode != Slice_opportunistic && is_complete_last_phase()) {
    /* See Note [Ending a major cycle]. */
    /* To handle the case where multiple domains try to finish the major cycle
       simultaneously, we loop until the current cycle has ended, ignoring
       whether [caml_try_run_on_all_domains] succeeds.

       If the phase becomes incomplete again (for example if a domain
       adds orphaned work), we give up on finishing the cycle now. */

    saved_major_cycle = caml_major_cycles_completed;

    struct cycle_callback_params params;
    params.force_compaction = force_compaction;

    while (saved_major_cycle == caml_major_cycles_completed
           && is_complete_last_phase())
    {
      if (barrier_participants) {
        stw_try_cycle_all_domains
              (domain_state, (void*)&params,
                participant_count, barrier_participants);
      } else {
        caml_try_run_on_all_domains
              (&stw_try_cycle_all_domains, (void*)&params, 0);
      }
    }
  }
}

void caml_opportunistic_major_collection_slice(intnat howmuch)
{
  major_collection_slice(howmuch, 0, 0, Slice_opportunistic, 0);
}

void caml_major_collection_slice(intnat howmuch)
{
  uintnat major_slice_epoch = atomic_load (&caml_major_slice_epoch);

  /* if this is an auto-triggered GC slice, make it interruptible */
  if (howmuch == AUTO_TRIGGERED_MAJOR_SLICE) {
    major_collection_slice(
        AUTO_TRIGGERED_MAJOR_SLICE,
        0,
        0,
        Slice_interruptible,
        0
        );
    if (caml_incoming_interrupts_queued()) {
      caml_gc_log("Major slice interrupted, rescheduling major slice");
      caml_request_major_slice(0);
    }
  } else {
    /* TODO: could make forced API slices interruptible, but would need to do
       accounting or pass up interrupt */
    major_collection_slice(howmuch, 0, 0, Slice_uninterruptible, 0);
  }
  /* Record that this domain has completed a major slice for this minor cycle.
   */
  Caml_state->major_slice_epoch = major_slice_epoch;
}

/*******************************************************************************
 * Major GC API
 ******************************************************************************/

struct finish_major_cycle_params {
  uintnat saved_major_cycles;
  int force_compaction;
};

static void stw_finish_major_cycle (caml_domain_state* domain, void* arg,
                                         int participating_count,
                                         caml_domain_state** participating)
{
  /* We must copy params because the leader may exit this
    before other domains do. There is at least one barrier somewhere
    in the major cycle ending, so we don't need one immediately
    after this. */
  struct finish_major_cycle_params params =
      *((struct finish_major_cycle_params*)arg);

  CAMLassert (domain == Caml_state);

  /* We are in a STW critical section here. There is no obvious call
     to a barrier at the end of the callback, but the [while] loop
     will only terminate when [caml_major_cycles_completed] is
     incremented, and this happens in [cycle_major_heap_from_stw_single]
     inside a barrier. */
  request_mark_phase();
  caml_empty_minor_heap_no_major_slice_from_stw
    (domain, (void*)0, participating_count, participating);
  CAMLassert (caml_marking_started());

  CAML_EV_BEGIN(EV_MAJOR_FINISH_CYCLE);
  while (params.saved_major_cycles == caml_major_cycles_completed) {
    major_collection_slice(10000000, participating_count, participating,
                           Slice_uninterruptible, params.force_compaction);
  }
  CAML_EV_END(EV_MAJOR_FINISH_CYCLE);
}

/* See Note [Why Gc.full_major runs three cycles] in gc_ctrl.c. */
/* See (W5) in Note [Stop-the-world sections] in domain.c. */
void caml_finish_major_cycle (int force_compaction)
{
  uintnat saved_major_cycles = caml_major_cycles_completed;

  while( saved_major_cycles == caml_major_cycles_completed ) {
    struct finish_major_cycle_params params;
    params.force_compaction = force_compaction;
    params.saved_major_cycles = caml_major_cycles_completed;

    caml_try_run_on_all_domains(&stw_finish_major_cycle, (void*)&params, 0);
  }
}

#ifdef DEBUG
int caml_mark_stack_is_empty(void)
{
  return Caml_state->mark_stack->count == 0;
}
#endif

static void empty_mark_stack (void)
{
  while (!Caml_state->marking_done){
    /* while, not if: it is possible for caml_empty_minor_heaps_once
       to actually do a full major GC cycle, and end up returning with
       caml_marking_started false, because the next cycle has started */
    while (!caml_marking_started()) {
      request_mark_phase();
      /* This calls caml_mark_roots_stw with the minor heap empty */
      caml_empty_minor_heaps_once();
    }
    mark(1000, MARK_DEFAULT);
    caml_handle_incoming_interrupts();
  }

  if (Caml_state->stat_blocks_marked)
    caml_gc_log("Finished marking major heap. Marked %" CAML_PRIuNAT " blocks",
                Caml_state->stat_blocks_marked);
  Caml_state->stat_blocks_marked = 0;
}

void caml_finish_marking (void)
{
  if (!Caml_state->marking_done) {
    CAML_EV_BEGIN(EV_MAJOR_FINISH_MARKING);
    empty_mark_stack();
    shrink_mark_stack();
    Caml_state->stat_major_words += Caml_state->allocated_words;
    Caml_state->current_ramp_up_allocated_words_diff +=
      Caml_state->allocated_words_suspended;
    Caml_state->allocated_words = 0;
    Caml_state->allocated_words_direct = 0;
    Caml_state->allocated_words_suspended = 0;
    Caml_state->allocated_words_resumed = 0;
    CAMLassert(Caml_state->marking_done);
    CAML_EV_END(EV_MAJOR_FINISH_MARKING);
  }
}

void caml_finish_sweeping (void)
{
  if (Caml_state->sweeping_done) return;
  CAML_EV_BEGIN(EV_MAJOR_FINISH_SWEEPING);
  while (!Caml_state->sweeping_done) {
    if (caml_sweep(Caml_state->shared_heap, 10) > 0) {
      /* just finished sweeping */
      CAMLassert(Caml_state->sweeping_done == 0);
      Caml_state->sweeping_done = 1;
      (void)caml_atomic_counter_decr(&num_domains_to_sweep);
      break;
    }
    caml_handle_incoming_interrupts();
  }
  CAML_EV_END(EV_MAJOR_FINISH_SWEEPING);
}

int caml_init_major_gc(caml_domain_state* d) {
  d->mark_stack = caml_stat_alloc_noexc(sizeof(struct mark_stack));
  if(d->mark_stack == NULL) {
    return -1;
  }
  d->mark_stack->stack =
    caml_stat_alloc_noexc(MARK_STACK_INIT_SIZE * sizeof(mark_entry));
  if(d->mark_stack->stack == NULL) {
    caml_stat_free(d->mark_stack);
    d->mark_stack = NULL;
    return -1;
  }
  d->mark_stack->count = 0;
  d->mark_stack->size = MARK_STACK_INIT_SIZE;
  caml_addrmap_init(&d->mark_stack->compressed_stack);
  d->mark_stack->compressed_stack_iter =
                  caml_addrmap_iterator(&d->mark_stack->compressed_stack);

  if (caml_gc_phase == Phase_sweep_main) {
    /* This fresh domain will allocate UNMARKED until we start
     * marking, so must mark in this cycle. */
    /* See (W1) in Note [Major GC phases and mark delay] in major_gc.h. */
    d->sweeping_done = 1;
    d->marking_done = 0;
    (void)caml_atomic_counter_incr(&num_domains_to_mark);
  } else {
    /* This fresh domain will allocate MARKED in this cycle,
     * so doesn't need to mark. */
    d->sweeping_done = 1;
    d->marking_done = 1;
  }

  /* Finalisers. Fresh domains participate in updating finalisers. */
  d->final_info = caml_alloc_final_info ();
  if(d->final_info == NULL) {
    caml_stat_free(d->mark_stack->stack);
    caml_stat_free(d->mark_stack);
    return -1;
  }
  d->ephe_info = caml_alloc_ephe_info();
  if(d->ephe_info == NULL) {
    caml_stat_free(d->final_info);
    caml_stat_free(d->mark_stack->stack);
    caml_stat_free(d->mark_stack);
    d->final_info = NULL;
    d->mark_stack = NULL;
    return -1;
  }
  (void)caml_atomic_counter_incr(&num_domains_to_final_update_first);
  (void)caml_atomic_counter_incr(&num_domains_to_final_update_last);

  return 0;
}

void caml_teardown_major_gc(void) {
  caml_domain_state* d = Caml_state;

/* At this point we have been removed from the STW participant set,
   so we may not access the gc phase. */
  int may_access_gc_phase = 0;

  /* Account for latest allocations, but do not write to the event ring since
     we are out of the STW participant set; the ring may be torn down
     concurrently. */
  update_major_slice_work (0, may_access_gc_phase, 0);
  CAMLassert(!caml_addrmap_iter_ok(&d->mark_stack->compressed_stack,
                                   d->mark_stack->compressed_stack_iter));
  caml_addrmap_clear(&d->mark_stack->compressed_stack);
  CAMLassert(d->mark_stack->count == 0);
  caml_stat_free(d->mark_stack->stack);
  caml_stat_free(d->mark_stack);
  d->mark_stack = NULL;
}
