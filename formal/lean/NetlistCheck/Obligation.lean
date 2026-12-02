import Lean
import Std.Tactic.BVDecide
import Lean.Elab.Tactic.BVDecide

/-!
# `#unsat_obligation`

`#unsat_obligation name := e` elaborates a closed `BVLogicalExpr`, bit-blasts
it with the `bv_decide` back end, asks an external SAT solver for an LRAT
certificate and adds `theorem name : e.Unsat`. The kernel checks the theorem
through `Std.Tactic.BVDecide.Reflect.unsat_of_verifyBVExpr_eq_true`, whose
verified LRAT checker runs as compiled code by `Lean.ofReduceBool`, so the
theorem also trusts the Lean compiler. These are the steps the `bv_decide`
tactic takes after it has reflected its goal; here the goal is reflected
already.

The solver is not trusted. It is `NOCLOOM_SAT_SOLVER`, or `cadical` next to
`lean`, and writes its proof into `NOCLOOM_SAT_DIR` (default: the current
directory), one file for each obligation and process. One line per obligation
reports its size and the bit-blast and solver times.
-/

namespace NetlistCheck.Symbolic

open Lean Elab Command Meta Std.Tactic.BVDecide

unsafe def evalLogical (e : Expr) : MetaM BVLogicalExpr :=
  evalExpr BVLogicalExpr (mkConst ``BVLogicalExpr) e

def cnfVars (cnf : Std.Sat.CNF Nat) : Nat :=
  cnf.foldl (fun m c => c.foldl (fun m l => max m (l.1 + 1)) m) 0

elab "#unsat_obligation " name:ident " := " t:term : command => do
  let n := name.getId
  liftTermElabM do
    let e ← Term.elabTerm t (some (mkConst ``BVLogicalExpr))
    Term.synthesizeSyntheticMVarsNoPostponing
    let e ← instantiateMVars e
    let t0 ← IO.monoMsNow
    let v ← unsafe evalLogical e
    let cnf := Std.Sat.AIG.toCNF v.bitblast.relabelNat
    let vars := cnfVars cnf
    let t1 ← IO.monoMsNow
    let appDir ← IO.appDir
    let solver := match ← IO.getEnv "NOCLOOM_SAT_SOLVER" with
      | some path => System.FilePath.mk path
      | none => appDir / "cadical"
    let dir := System.FilePath.mk ((← IO.getEnv "NOCLOOM_SAT_DIR").getD ".")
    let res ← Lean.Elab.Tactic.BVDecide.Frontend.runExternal cnf solver
      (dir / s!"{n}.{← IO.Process.getPID}.{← IO.monoNanosNow}.lrat") true 3600 false
    let t2 ← IO.monoMsNow
    match res with
    | .error _ =>
      throwError "obligation {n} is satisfiable ({vars} variables, {cnf.length} clauses)"
    | .ok cert =>
      let certName := n ++ `cert
      addAndCompile (.defnDecl (mkDefinitionValEx certName [] (mkConst ``String) (mkStrLit cert)
        .abbrev .safe [certName]))
      let checkName := n ++ `check
      let check := mkApp2 (mkConst ``Reflect.verifyBVExpr) e (mkConst certName)
      addAndCompile (.defnDecl (mkDefinitionValEx checkName [] (mkConst ``Bool) check
        .abbrev .safe [checkName]))
      let ok := mkApp3 (mkConst ``Lean.ofReduceBool) (mkConst checkName) (mkConst ``Bool.true)
        (← mkEqRefl (mkConst ``Bool.true))
      let proof := mkApp3 (mkConst ``Reflect.unsat_of_verifyBVExpr_eq_true) e (mkConst certName) ok
      addDecl (.thmDecl (mkTheoremValEx n [] (mkApp (mkConst ``BVLogicalExpr.Unsat) e) proof []))
      logInfo m!"OBLIGATION {n} variables={vars} clauses={cnf.length} certificate={cert.length} \
        bitblast_ms={t1 - t0} solver_ms={t2 - t1}"

end NetlistCheck.Symbolic
