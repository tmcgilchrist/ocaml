/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*             Damien Doligez, projet Para, INRIA Rocquencourt            */
/*                                                                        */
/*   Copyright 1997 Institut National de Recherche en Informatique et     */
/*     en Automatique.                                                    */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

/* Operations on weak arrays */

#ifndef CAML_WEAK_H
#define CAML_WEAK_H

#include "mlvalues.h"

#ifdef __cplusplus
extern "C" {
#endif

extern value caml_ephe_none, caml_ephe_locked;

#ifdef __cplusplus
}
#endif

#ifdef CAML_INTERNALS

/* Note [Ephemeron marking rounds]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
   An ephemeron keeps its data alive only if the ephemeron and all its
   keys are alive. Ephemerons have Abstract_tag, so ordinary marking never
   looks inside them; their data is marked only by ephe_mark (major_gc.c).
   Marking one ephemeron's data can mark the keys of other ephemerons,
   possibly owned by other domains, so one pass is not enough: the major
   GC repeats ephemeron marking in global *rounds* until nothing changes.

   Each domain owns the ephemerons it created or adopted, on the two lists
   below. At the start of marking, prepare_for_ephe_marking moves [live] to
   [todo]. In a major slice, ephe_mark walks [todo]: an ephemeron that is
   marked and whose keys are all marked (or immediate or none) has its
   data darkened and moves to [live]; the others stay on [todo] for
   the next round. [cursor] lets a walk resume in a later slice within the
   same round, and [round] records the last round this domain completed.

   The global state is ephe_round_info in major_gc.c:
   - round: the current round number, starting at 1;
   - num_domains_todo: domains whose [todo] list is not empty. A domain
     whose list becomes empty leaves for the rest of the cycle
     (ephe_todo_list_emptied);
   - num_domains_done: domains that walked their whole [todo] list in the
     current round and ended with an empty mark stack.

   A new round starts (ephe_next_round) only when the last domain with
   marking work empties its mark stack, in mark() (major_gc.c), because a
   round that began earlier would judge keys with incomplete marking
   (#14774). That domain advances the round before it decrements
   num_domains_to_mark, so no domain can see all marking done while the
   round is stale. Any darkening, including by the mutator, reopens
   marking (caml_darken), and so forces another round once it finishes.

   Ephemeron marking is therefore finished when num_domains_to_mark is 0
   and num_domains_done == num_domains_todo: every domain with undecided
   ephemerons has examined all of them since the last marking work ended.
   The phase-change predicates in major_gc.c check this inside a barrier.
   A new round needs new marking work, which marks at least one block, and
   the heap is finite, so the process terminates.

   (W1) After darkening a data value, ephe_mark marks from it at once
   (mark with MARK_NO_FINISH) so that ephemerons later in the same list,
   whose keys it reaches, succeed in the same round (#14688). ephe_mark
   reverses the list onto [live] and ephe_sweep reverses it again, so
   ephemerons stay sorted in the order in which their data was found
   alive, and one round usually suffices in the next cycle.

   (W2) Ephemeron marking continues in Phase_mark_final, since darkening
   Gc.finalise values may reach keys (see Note [Finalisers and GC phases]
   in finalise.c).

   (W3) A terminating domain cannot take part in later rounds. If marking
   is in progress it forces all its [todo] ephemerons and their data alive
   for this cycle (EPHE_MARK_FORCE_ALIVE) and orphans its lists; dead keys
   are still erased when the ephemerons are cleaned.

   (W4) Ephemerons on [live] are not revisited in this cycle. A mutator
   write into one must not make its data depend on an unmarked value; see
   Note [Ephemerons and the mutator] in weak.c.
*/

struct caml_ephe_info {
  value todo;
  /* Ephemerons which need to be marked and swept in the current
     cycle. An ephemeron which is alive, after marking, goes into the
     live list after cleaning it of keys and releasing the data if any
     of the keys is unreachable. */

  value live;
  /* Ephemerons which are alive (marked). The keys of these ephemerons
     may be unmarked if these ephemerons were the target of a blit
     operation. The data field is never unmarked. */

  uintnat round;
  /* Records the number of the round of ephemeron marking most
   * recently completed in the current cycle. */

  struct {
    value* todop;
    uintnat round;
  } cursor;
  /* This "cursor" structure records progress when marking ephemerons
   * for some ephemeron round; `todop` indicates a pointer in the
   * `todo` list above, and `round` is the round number. */
};

/** The first field 0:  weak list;
       second field 1:  data;
       others       2..:  keys;

    A weak pointer is an ephemeron with the data at caml_ephe_none
    If fields are added, don't forget to update weak.ml, [additional_values],
    and obj.ml, [Ephemeron.additional_values].
 */

#define CAML_EPHE_LINK_OFFSET 0
#define CAML_EPHE_DATA_OFFSET 1
#define CAML_EPHE_FIRST_KEY 2
#define CAML_EPHE_MAX_WOSIZE (Max_wosize - CAML_EPHE_FIRST_KEY)

#define Ephe_link(e) (*(Op_val(e) + CAML_EPHE_LINK_OFFSET))
#define Ephe_data(e) (*(Op_val(e) + CAML_EPHE_DATA_OFFSET))
#define Ephe_data_addr(e) (Op_atomic_val(e) + CAML_EPHE_DATA_OFFSET)

value caml_ephe_await_key(value ephe, uintnat i);

Caml_inline value Ephe_key(value ephe, uintnat i)
{
  value v = atomic_load_acquire(Op_atomic_val(ephe) + i);
  if (v == caml_ephe_locked)
    return caml_ephe_await_key(ephe, i);
  else
    return v;
}

struct caml_ephe_info* caml_alloc_ephe_info (void);
void caml_ephe_clean(value e);

// returns the last element of the ephemeron list, or 0 if it is empty
value caml_ephe_list_tail(value li);

value caml_ephe_list_cons(value e, value li);
value caml_ephe_list_append(value front, value back);
value caml_ephe_list_append_seg(value first, value last, value back);

void caml_ephe_list_cons_inplace(value e, value *li);
void caml_ephe_list_append_inplace(value e, value *li);

value caml_ephe_list_pop(value *li);


#endif /* CAML_INTERNALS */

#endif /* CAML_WEAK_H */
