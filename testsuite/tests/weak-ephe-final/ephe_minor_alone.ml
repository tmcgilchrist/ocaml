(* TEST *)

(* Ephemerons with young keys and data, collected by a minor GC while a
   single domain is running. The minor GC then decides precisely which
   ephemeron data is alive: the data is promoted only if every young key
   survives the minor collection. *)

module E = Obj.Ephemeron

let make key data =
  let e = E.create 1 in
  E.set_key e 0 (Obj.repr key);
  E.set_data e (Obj.repr data);
  e

let has_data e = Option.is_some (E.get_data e)
let has_key e = Option.is_some (E.get_key e 0)

let check name b = Printf.printf "%s: %s\n%!" name (if b then "ok" else "FAIL")

(* (a) A key kept alive only by the stack keeps its data. *)
let () =
  Gc.minor ();
  let key = ref 1 in
  let e = make key (ref 2) in
  Gc.minor ();
  check "stack key keeps data" (has_key e && has_data e);
  (match E.get_data e with
   | Some d -> check "data intact" (!(Obj.obj d : int ref) = 2)
   | None -> ());
  ignore (Sys.opaque_identity key)

(* (b) Data that references its key does not keep the key alive. *)
let () =
  Gc.minor ();
  let e =
    let key = ref 1 in
    make key (key, ref 2)
  in
  Gc.minor ();
  check "data referencing key: key cleared" (not (has_key e));
  check "data referencing key: data cleared" (not (has_data e))

(* (c) Data of one ephemeron keeps the key of another alive. *)
let () =
  Gc.minor ();
  let k1 = ref 1 in
  let e1, e2 =
    let k2 = ref 2 in
    make k1 k2, make k2 (ref 3)
  in
  Gc.minor ();
  check "chain: first data" (has_data e1);
  check "chain: second key" (has_key e2);
  check "chain: second data" (has_data e2);
  ignore (Sys.opaque_identity k1)

(* (d) The data of an ephemeron whose young key dies is not promoted. *)
let () =
  Gc.minor ();
  let before = (Gc.quick_stat ()).promoted_words in
  let e = make (ref 0) (List.init 1000 Fun.id) in
  Gc.minor ();
  let promoted = (Gc.quick_stat ()).promoted_words -. before in
  check "dead key: cleared" (not (has_key e) && not (has_data e));
  check "dead key: data not promoted" (promoted < 1000.);
  if promoted >= 1000. then Printf.printf "  promoted %.0f words\n" promoted

(* (e) A forced lazy key is a Forward block, which the minor GC
   short-circuits instead of promoting. It is still alive. *)
let () =
  Gc.minor ();
  let key = lazy (ref 1) in
  ignore (Lazy.force key);
  let e = make key (ref 2) in
  Gc.minor ();
  check "forced lazy key keeps data" (has_key e && has_data e);
  ignore (Sys.opaque_identity key)

(* (f) An infix pointer (a function from a recursive set) as key. *)
let () =
  Gc.minor ();
  let n = Sys.opaque_identity 1 in
  let rec f x = if x = 0 then n else g (x - 1)
  and g x = if x = 0 then n + 1 else f (x - 1) in
  let e = make g (ref 2) in
  Gc.minor ();
  check "infix key keeps data" (has_key e && has_data e);
  let (_ : int -> int) = Sys.opaque_identity f in
  let (_ : int -> int) = Sys.opaque_identity g in ()
