(* TEST

 ocamlopt_flags = "-g";
 set TSAN_OPTIONS="detect_deadlocks=0";

 tsan;
 native;

*)

(* This is a regression test for #15450: the generic functions such as
   [caml_apply2] were not instrumented with [__tsan_func_entry] and
   [__tsan_func_exit], but [caml_tsan_exit_on_raise] still exits their frames,
   so each exception raised through them underflowed TSan's shadow stack. *)

let f : int -> int -> unit = Sys.opaque_identity (fun _ -> raise Exit)

let () =
  for _ = 1 to 1000 do
    try f 1 2 with Exit -> ()
  done
