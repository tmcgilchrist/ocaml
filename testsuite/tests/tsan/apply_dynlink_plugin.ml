(* [caml_apply5] is not linked into every program, so this plugin gets its own
   copy from its shared startup file. *)

let f : int -> int -> int -> int -> int -> unit =
  Sys.opaque_identity (fun _ -> raise Exit)

let () =
  for _ = 1 to 1000 do
    try f 1 2 3 4 5 with Exit -> ()
  done
