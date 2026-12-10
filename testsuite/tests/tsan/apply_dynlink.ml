(* TEST

 set TSAN_OPTIONS="detect_deadlocks=0";

 include dynlink;
 readonly_files = "apply_dynlink_plugin.ml";
 tsan;
 native-dynlink;
 setup-ocamlopt.byte-build-env;
 {
   program = "apply_dynlink_plugin.cmxs";
   flags = "-shared";
   all_modules = "apply_dynlink_plugin.ml";
   ocamlopt.byte;
 }{
   program = "${test_build_directory}/apply_dynlink.exe";
   libraries += "dynlink";
   all_modules = "apply_dynlink.ml";
   ocamlopt.byte;
   run;
 }

*)

(* This is a regression test for #15450, for the generic functions of a
   plugin: see apply_raise.ml. *)

let () = Dynlink.loadfile "apply_dynlink_plugin.cmxs"
