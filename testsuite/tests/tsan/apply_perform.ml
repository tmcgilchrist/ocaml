(* TEST

 ocamlopt_flags = "-g";
 set TSAN_OPTIONS="detect_deadlocks=0";

 tsan;
 native;

*)

(* This is a regression test for #15450: performing an effect exits the
   frames of the generic functions such as [caml_apply2], which were not
   instrumented with [__tsan_func_entry]. A continuation that is discontinued,
   or never resumed, then left TSan's shadow stack underflowed. *)

open Effect

type _ t += E : unit t

let f : int -> int -> unit =
  Sys.opaque_identity (fun _ -> perform E; fun _ -> ())

let handle (resume : (unit, unit) Deep.continuation -> unit) =
  Deep.match_with (fun () -> f 1 2) ()
    { retc = Fun.id;
      exnc = raise;
      effc = fun (type a) (e : a t) ->
        match e with
        | E -> Some (fun (k : (a, _) Deep.continuation) -> resume k)
        | _ -> None }

let () =
  for _ = 1 to 1000 do
    try handle (fun k -> Deep.discontinue k Exit) with Exit -> ()
  done;
  for _ = 1 to 1000 do
    handle (fun _ -> ())
  done
