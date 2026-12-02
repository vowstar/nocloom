import NetlistCheck.Symbolic
import NetlistCheck.NetlistText

/-!
# Obligations from a fragment of a netlist

Building an obligation from the whole netlist costs time in proportion to the
netlist, however small the part is. A `Fragment` lists only the values that
the equations and formulas of one part mention. `obligationFrag` builds the
obligation from the fragment alone. `Fragment.fits` compares the fragment
with the netlist: each listed value is the netlist's value, and each kept
register is a register of the netlist. `fragment_sound` then gives the result
on every edge of the netlist as `Symbolic.lean` models it: one common rising
edge of every register. A formula that reads a register after the edge holds
for the circuit only when the netlist has one clock and no clock gate. The
netlist is read once per part, by `fits`, and never by the SAT obligations.
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

/-- Values by number: `keep` marks the values whose equation the obligation
    uses. The other listed values give widths and constants. -/
structure Fragment where
  size : Nat
  rows : List (Nat × Value × Bool)
  states : List State
  deriving Repr, Inhabited

/-- A netlist that holds the listed values and nothing else. Only widths and
    constants are read from it. -/
def Fragment.netlist (f : Fragment) : Netlist :=
  { (default : Netlist) with
    values := f.rows.foldl (fun a r => a.setIfInBounds r.1 r.2.1)
      (Array.replicate f.size ⟨0, .input 0⟩) }

def parseFragment (text : String) : Except String Fragment := do
  let mut f : Fragment := ⟨0, [], []⟩
  for line in text.splitOn "\n" do
    match line.splitOn " " with
    | ["size", n] => f := { f with size := ← natOf n }
    | "v" :: keep :: i :: w :: op :: args =>
      let v : Value := ⟨← natOf w, ← opOf op (← args.mapM natOf)⟩
      f := { f with rows := (← natOf i, v, keep == "1") :: f.rows }
    | ["s", o, n, c, r, v] =>
      f := { f with states := ⟨← natOf o, ← natOf n, ← natOf c, some (← natOf r, ← natOf v)⟩ ::
        f.states }
    | ["s", o, n, c] => f := { f with states := ⟨← natOf o, ← natOf n, ← natOf c, none⟩ :: f.states }
    | [""] => pure ()
    | _ => throw s!"not a fragment record: {line}"
  return f

def Atom.sigs : Atom → List Sig
  | .bit s _ | .is s _ => [s]
  | .same s t => [s, t]
  | .ghost _ | .ghostNext _ => []

def Formula.sigsAll (p : Sig → Bool) : Formula → Bool
  | .literal a => a.sigs.all p
  | .const _ => true
  | .not f => Formula.sigsAll p f
  | .gate _ f g => Formula.sigsAll p f && Formula.sigsAll p g
  | .ite c f g => Formula.sigsAll p c && Formula.sigsAll p f && Formula.sigsAll p g

/-- `system ∧ hyp ∧ ¬goal` from the fragment alone. -/
def obligationFrag (f : Fragment) (obs : Observer) (hyp goal : Formula) : BVLogicalExpr :=
  let m := f.netlist
  .gate .and
    (.gate .and (conj ((f.rows.filter (·.2.2)).map fun r => valueEq m r.1 r.2.1))
      (.gate .and (conj (f.states.map (nextEq m)))
        (conj (obs.map fun (g, h) => ghostEq m g h))))
    (.gate .and (Formula.compile m hyp) (.not (Formula.compile m goal)))

/-- The fragment agrees with netlist `n` wherever an obligation over these
    formulas reads it. -/
def Fragment.fits (f : Fragment) (n : Netlist) (obs : Observer) (G : Nat) (fs : List Formula) :
    Bool :=
  let m := f.netlist
  let same := fun (s : Sig) => s.width m == s.width n
  f.rows.all (fun r => !r.2.2 || (n.values[r.1]? == some r.2.1 &&
    r.2.1.op.operands.all fun a => m.width a == n.width a && m.lit a == n.lit a)) &&
  f.states.all (fun s => n.states.toList.contains s && m.width s.output == n.width s.output) &&
  obs.all (fun p => decide (p.1 < G) && Formula.ok n G p.2 && Formula.sigsAll same p.2) &&
  fs.all fun h => Formula.ok n G h && Formula.sigsAll same h

section Congruence

variable {m n : Netlist}

theorem valueEq_congr {i : Nat} {v : Value}
    (h : ∀ a ∈ v.op.operands, m.width a = n.width a ∧ m.lit a = n.lit a) :
    valueEq m i v = valueEq n i v := by
  rcases v with ⟨w, op⟩
  cases op with
  | input _ | const _ | state _ | gate _ _ _ => rfl
  | not a | keep a | and a b | or a b | xor a b | sub a b | select c a b => rfl
  | zext a =>
    have ha := (h a (by simp [Op.operands])).1
    simp only [valueEq]
    generalize m.width a = x at ha ⊢
    subst ha
    rfl
  | ult a b | eq a b =>
    have ha := (h a (by simp [Op.operands])).1
    simp only [valueEq]
    generalize m.width a = x at ha ⊢
    subst ha
    rfl
  | concat a b =>
    have ha := (h a (by simp [Op.operands])).1
    have hb := (h b (by simp [Op.operands])).1
    have key : ∀ (x y : Nat) (_ : x = n.width a) (_ : y = n.width b) (p : x + y = x + y),
        (BoolExpr.literal (BVPred.bin (nowAt (x + y) i) .eq
          ((nowAt x a).append (nowAt y b) p)) : BVLogicalExpr) =
        .literal (BVPred.bin (nowAt (n.width a + n.width b) i) .eq
          ((nowAt (n.width a) a).append (nowAt (n.width b) b) rfl)) := by
      intro x y hx hy p
      subst hx hy
      rfl
    simp only [valueEq]
    exact key _ _ ha hb _
  | slice a o =>
    have ha := (h a (by simp [Op.operands])).1
    have ho := (h o (by simp [Op.operands])).2
    simp only [valueEq]
    generalize m.width a = x at ha ⊢
    generalize m.lit o = y at ho ⊢
    subst ha ho
    rfl

theorem nextEq_congr {s : State} (h : m.width s.output = n.width s.output) :
    nextEq m s = nextEq n s := by
  simp only [nextEq]
  generalize m.width s.output = x at h ⊢
  subst h
  rfl

theorem Atom.compile_congr {a : Atom} (h : ∀ s ∈ a.sigs, s.width m = s.width n) :
    a.compile m = a.compile n := by
  cases a with
  | bit s b =>
    have hs := h s (by simp [Atom.sigs])
    simp only [Atom.compile]
    generalize s.width m = x at hs ⊢
    subst hs
    rfl
  | «is» s k =>
    have hs := h s (by simp [Atom.sigs])
    simp only [Atom.compile]
    generalize s.width m = x at hs ⊢
    subst hs
    rfl
  | same s t =>
    have ht := h t (by simp [Atom.sigs])
    simp only [Atom.compile]
    generalize t.width m = x at ht ⊢
    subst ht
    rfl
  | ghost g => rfl
  | ghostNext g => rfl

theorem Formula.compile_congr :
    ∀ {f : Formula}, Formula.sigsAll (fun s => s.width m == s.width n) f = true →
      Formula.compile m f = Formula.compile n f
  | .literal a, h => by
    simp only [Formula.sigsAll, List.all_eq_true, beq_iff_eq] at h
    simp only [Formula.compile]
    rw [Atom.compile_congr h]
  | .const _, _ => rfl
  | .not f, h => by
    simp only [Formula.compile]
    rw [Formula.compile_congr (f := f) (by simpa [Formula.sigsAll] using h)]
  | .gate g f k, h => by
    simp only [Formula.sigsAll, Bool.and_eq_true] at h
    simp only [Formula.compile]
    rw [Formula.compile_congr h.1, Formula.compile_congr h.2]
  | .ite c f k, h => by
    simp only [Formula.sigsAll, Bool.and_eq_true] at h
    simp only [Formula.compile]
    rw [Formula.compile_congr h.1.1, Formula.compile_congr h.1.2, Formula.compile_congr h.2]

end Congruence

/-- An unsatisfiable fragment obligation holds on every clock edge of a
    netlist that the fragment fits. -/
theorem fragment_sound {n : Netlist} {G : Nat} (hwf : n.wf = true) {f : Fragment}
    {obs : Observer} {hyp goal : Formula} {fs : List Formula}
    (fits : f.fits n obs G fs = true) (hh : hyp ∈ fs) (hg : goal ∈ fs)
    (unsat : (obligationFrag f obs hyp goal).Unsat)
    (e : Edge) (steps : obs.steps n e) (h : Formula.eval n e hyp = true) :
    Formula.eval n e goal = true := by
  simp only [Fragment.fits, Bool.and_eq_true, List.all_eq_true] at fits
  obtain ⟨⟨⟨rows, states⟩, observer⟩, formulas⟩ := fits
  have okH := formulas hyp hh
  have okG := formulas goal hg
  have := unsat (assignment n G e)
  have r1 : (conj ((f.rows.filter (·.2.2)).map fun r => valueEq f.netlist r.1 r.2.1)).eval
      (assignment n G e) = true := by
    refine conj_eval ?_
    intro x hx
    obtain ⟨r, hr, rfl⟩ := List.mem_map.mp hx
    have hr' := List.mem_filter.mp hr
    have row := rows r hr'.1
    simp only [hr'.2, Bool.not_true, Bool.false_or, Bool.and_eq_true, beq_iff_eq,
      List.all_eq_true] at row
    rw [valueEq_congr fun a ha => row.2 a ha]
    exact valueEq_holds hwf row.1
  have r2 : (conj (f.states.map (nextEq f.netlist))).eval (assignment n G e) = true := by
    refine conj_eval ?_
    intro x hx
    obtain ⟨s, hs, rfl⟩ := List.mem_map.mp hx
    have st := states s hs
    simp only [beq_iff_eq, List.contains_iff_mem] at st
    rw [nextEq_congr st.2]
    exact nextEq_holds hwf st.1
  have r3 : (conj (obs.map fun (g, h) => ghostEq f.netlist g h)).eval (assignment n G e) =
      true := by
    refine conj_eval ?_
    intro x hx
    obtain ⟨p, hp, rfl⟩ := List.mem_map.mp hx
    have o := observer p hp
    simp only [decide_eq_true_eq] at o
    show (ghostEq f.netlist p.1 p.2).eval _ = true
    have : ghostEq f.netlist p.1 p.2 = ghostEq n p.1 p.2 := by
      simp only [ghostEq, Formula.compile_congr o.2]
      rfl
    rw [this]
    exact ghostEq_holds hwf o.1.1 o.1.2 (steps p hp)
  simp only [obligationFrag, BVLogicalExpr.eval_gate, BVLogicalExpr.eval_not, Gate.eval, r1, r2, r3,
    Formula.compile_congr okH.2, Formula.compile_congr okG.2, Formula.compile_eval hwf okH.1,
    Formula.compile_eval hwf okG.1, h, Bool.true_and] at this
  simpa using this

end NetlistCheck.Symbolic
