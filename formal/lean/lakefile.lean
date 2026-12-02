import Lake
open Lake DSL

package «NocLoom» where

@[default_target]
lean_lib «GenericNoC» where
  roots := #[`GenericNoC]

-- Generated RTL read back and compared with its netlist (NetlistCheck/Sound.lean).
lean_lib «NetlistCheck» where
  roots := #[`NetlistCheck]

lean_exe «netlist_check» where
  root := `NetlistCheck.Main

-- The netlist run cycle by cycle against a simulator (NetlistCheck/Trace.lean).
lean_exe «netlist_trace» where
  root := `NetlistCheck.TraceMain

-- The netlist cut checked against its components (NetlistCheck/SplitMain.lean).
lean_exe «netlist_split» where
  root := `NetlistCheck.SplitMain
