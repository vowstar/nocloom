import NetlistCheck.SymbolicPorts

/-!
# Observers beside a run

An observer is a list of ghost bits, each with an update formula over the
circuit values and the ghost bits of the edge before. `ghostRun` gives the
ghost bits along a run, so the bit-vector obligations of `Symbolic.lean` can
speak about them. Chains of ghost bits count consecutive edges where a
condition holds: `Brief` turns such a count into a bound on waits.
-/
namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

variable {n : Netlist}

/-! ## Observers -/

def Atom.noNextGhost : Atom → Bool
  | .ghostNext _ => false
  | _ => true

def Formula.noNextGhost : Formula → Bool
  | .literal a => a.noNextGhost
  | .const _ => true
  | .not f => Formula.noNextGhost f
  | .gate _ f h => Formula.noNextGhost f && Formula.noNextGhost h
  | .ite c f h => Formula.noNextGhost c && Formula.noNextGhost f && Formula.noNextGhost h

def Atom.noGhost : Atom → Bool
  | .ghost _ | .ghostNext _ => false
  | _ => true

def Formula.noGhost : Formula → Bool
  | .literal a => a.noGhost
  | .const _ => true
  | .not f => Formula.noGhost f
  | .gate _ f h => Formula.noGhost f && Formula.noGhost h
  | .ite c f h => Formula.noGhost c && Formula.noGhost f && Formula.noGhost h

theorem Formula.eval_ghost' (e : Edge) (g' : Nat → Bool) :
    ∀ {f : Formula}, Formula.noNextGhost f = true →
      Formula.eval n { e with ghost' := g' } f = Formula.eval n e f
  | .literal a, h => by
    cases a <;> simp_all [Formula.noNextGhost, Atom.noNextGhost, Formula.eval, Atom.eval,
      Sig.value]
  | .const _, _ => rfl
  | .not f, h => by
    have := Formula.eval_ghost' e g' (f := f) (by simpa [Formula.noNextGhost] using h)
    simp only [Formula.eval] at this ⊢
    simp [this]
  | .gate _ f k, h => by
    simp only [Formula.noNextGhost, Bool.and_eq_true] at h
    have h1 := Formula.eval_ghost' e g' (f := f) h.1
    have h2 := Formula.eval_ghost' e g' (f := k) h.2
    simp only [Formula.eval] at h1 h2 ⊢
    simp [h1, h2]
  | .ite c f k, h => by
    simp only [Formula.noNextGhost, Bool.and_eq_true] at h
    have h0 := Formula.eval_ghost' e g' (f := c) h.1.1
    have h1 := Formula.eval_ghost' e g' (f := f) h.1.2
    have h2 := Formula.eval_ghost' e g' (f := k) h.2
    simp only [Formula.eval] at h0 h1 h2 ⊢
    simp [h0, h1, h2]

theorem Formula.eval_noGhost (e : Edge) (g g' : Nat → Bool) :
    ∀ {f : Formula}, Formula.noGhost f = true →
      Formula.eval n { e with ghost := g, ghost' := g' } f = Formula.eval n e f
  | .literal a, h => by
    cases a <;> simp_all [Formula.noGhost, Atom.noGhost, Formula.eval, Atom.eval, Sig.value]
  | .const _, _ => rfl
  | .not f, h => by
    have := Formula.eval_noGhost e g g' (f := f) (by simpa [Formula.noGhost] using h)
    simp only [Formula.eval] at this ⊢
    simp [this]
  | .gate _ f k, h => by
    simp only [Formula.noGhost, Bool.and_eq_true] at h
    have h1 := Formula.eval_noGhost e g g' (f := f) h.1
    have h2 := Formula.eval_noGhost e g g' (f := k) h.2
    simp only [Formula.eval] at h1 h2 ⊢
    simp [h1, h2]
  | .ite c f k, h => by
    simp only [Formula.noGhost, Bool.and_eq_true] at h
    have h0 := Formula.eval_noGhost e g g' (f := c) h.1.1
    have h1 := Formula.eval_noGhost e g g' (f := f) h.1.2
    have h2 := Formula.eval_noGhost e g g' (f := k) h.2
    simp only [Formula.eval] at h0 h1 h2 ⊢
    simp [h0, h1, h2]

/-- Ghost bits along a run: cleared before the first edge, then each bit takes
    its formula over the edge before. -/
def ghostRun (n : Netlist) (obs : Observer) (r : Run n) : Nat → Nat → Bool
  | 0 => fun _ => false
  | t + 1 => fun g =>
    match obs.lookup g with
    | some f => Formula.eval n ⟨r.inp t, r.cur t, ghostRun n obs r t, fun _ => false⟩ f
    | none => false

/-- Ghost indices are distinct and formulas read no ghost bit after the edge. -/
def Observer.ready (obs : Observer) : Bool :=
  decide (obs.map (·.1)).Nodup && obs.all fun p => Formula.noNextGhost p.2

theorem lookup_of_mem {obs : Observer} (nodup : (obs.map (·.1)).Nodup) :
    ∀ {p}, p ∈ obs → obs.lookup p.1 = some p.2 := by
  induction obs with
  | nil => simp
  | cons q rest ih =>
    intro p hp
    simp only [List.map_cons, List.nodup_cons, List.mem_map] at nodup
    rcases List.mem_cons.mp hp with rfl | hp
    · simp [List.lookup]
    · have hne : p.1 ≠ q.1 := fun h => nodup.1 ⟨p, hp, h⟩
      have : (p.1 == q.1) = false := by simpa using hne
      simp [List.lookup, this, ih nodup.2 hp]

theorem ghostRun_steps {obs : Observer} (ready : obs.ready = true) (r : Run n) (t : Nat) :
    obs.steps n (r.edge (ghostRun n obs r) t) := by
  simp only [Observer.ready, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at ready
  intro p hp
  simp only [Run.edge, ghostRun, lookup_of_mem ready.1 hp]
  exact (Formula.eval_ghost' (n := n) ⟨r.inp t, r.cur t, ghostRun n obs r t, fun _ => false⟩
    _ (ready.2 p hp)).symm

theorem ghostRun_succ {obs : Observer} (ready : obs.ready = true) (r : Run n) {g : Nat}
    {f : Formula} (h : (g, f) ∈ obs) (t : Nat) :
    ghostRun n obs r (t + 1) g = Formula.eval n (r.edge (ghostRun n obs r) t) f :=
  ghostRun_steps ready r t (g, f) h

/-! ## Named signals -/

/-- The value that drives output port `name`. -/
def outputValue (n : Netlist) (name : String) : Option Nat :=
  match portIndex n name with
  | some p => (n.drivers.find? (·.1 == p)).map (·.2)
  | none => none

/-- The netlist value at port `name`: the value that reads the input, or the
    value that drives the output. -/
def signalValue (n : Netlist) (name : String) : Option Nat :=
  (inputValue n name).or (outputValue n name)

def signal (n : Netlist) (inp cur : Nat → Nat) (name : String) : Nat :=
  match signalValue n name with
  | some i => n.eval inp cur i
  | none => 0

/-- Port `name` carries 1 on edge `t`. -/
def Run.hi (r : Run n) (name : String) (t : Nat) : Bool :=
  signal n (r.inp t) (r.cur t) name == 1

/-- A handshake on channel `ch` of the port with prefix `pre`. -/
def Run.fire (r : Run n) (pre ch : String) (t : Nat) : Bool :=
  r.hi (pre ++ ch ++ "valid") t && r.hi (pre ++ ch ++ "ready") t

/-- The valid of channel `ch` is high. -/
def Run.valid (r : Run n) (pre ch : String) (t : Nat) : Bool := r.hi (pre ++ ch ++ "valid") t

/-- Channel `ch` holds valid without ready. -/
def Run.stalled (r : Run n) (pre ch : String) (t : Nat) : Bool :=
  r.hi (pre ++ ch ++ "valid") t && !r.hi (pre ++ ch ++ "ready") t


/-- `cond` never holds on more than `k` consecutive edges. -/
def Brief (k : Nat) (cond : Nat → Bool) : Prop :=
  ∀ t, ∃ i, i ≤ k ∧ cond (t + i) = false

/-- Port names of the direct pair: the reset input and the two port prefixes. -/
structure AxiNames where
  rst : String
  src : String
  tgt : String

variable (r : Run n)


/-! ## Observer formulas -/

/-- The netlist value of the reset input that gates every chain. -/
structure AxiProbe where
  rst : Nat
  deriving DecidableEq, Repr, Inhabited


def hiF (i : Nat) : Formula := .literal (.is (.now i) 1)
def ghostF (g : Nat) : Formula := .literal (.ghost g)
def andF (f h : Formula) : Formula := .gate .and f h
def orF (f h : Formula) : Formula := .gate .or f h

namespace AxiProbe

variable (p : AxiProbe)

/-- Ghost `base + j` holds when `cond` held on the `j + 1` edges before. -/
def chain (base len : Nat) (cond : Formula) : Observer :=
  (List.range len).map fun j =>
    (base + j, andF (andF (hiF p.rst) cond) (if j = 0 then .const true else ghostF (base + j - 1)))

end AxiProbe


/-! ## Formulas against named signals -/

theorem hiF_eval {name : String} {i : Nat} (h : signalValue n name = some i)
    (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (hiF i) = r.hi name t := by
  simp [hiF, Formula.eval, Atom.eval, Sig.value, Run.edge, Run.hi, signal, h]

theorem ghostF_eval (g : Nat → Nat → Bool) (t j : Nat) :
    Formula.eval n (r.edge g t) (ghostF j) = g t j := by
  simp [ghostF, Formula.eval, Atom.eval, Run.edge]

theorem andF_eval (e : Edge) (f h : Formula) :
    Formula.eval n e (andF f h) = (Formula.eval n e f && Formula.eval n e h) := by
  simp [andF, Formula.eval, Gate.eval]

theorem orF_eval (e : Edge) (f h : Formula) :
    Formula.eval n e (orF f h) = (Formula.eval n e f || Formula.eval n e h) := by
  simp [orF, Formula.eval, Gate.eval]

theorem notF_eval (e : Edge) (f : Formula) :
    Formula.eval n e (.not f) = !Formula.eval n e f := by
  simp [Formula.eval]

theorem constF_eval (e : Edge) (b : Bool) : Formula.eval n e (.const b) = b := rfl


/-! ## Ghost bits against the readable traces -/

theorem chain_mem {p : AxiProbe} {base len j : Nat} {cond : Formula} (hj : j < len) :
    (base + j, andF (andF (hiF p.rst) cond)
      (if j = 0 then .const true else ghostF (base + j - 1))) ∈ p.chain base len cond :=
  List.mem_map.mpr ⟨j, List.mem_range.mpr hj, rfl⟩

/-- A chain bit that is set saw its condition on the edges before it. -/
theorem chain_held {obs : Observer} (ready : obs.ready = true) {p : AxiProbe}
    {base len : Nat} {cond : Formula} (sub : ∀ q ∈ p.chain base len cond, q ∈ obs)
    {E : Nat → Bool} (he : ∀ t, Formula.eval n (r.edge (ghostRun n obs r) t) cond = E t) :
    ∀ j, j < len → ∀ t, ghostRun n obs r t (base + j) = true →
      j < t ∧ ∀ i, i ≤ j → E (t - 1 - i) = true := by
  intro j
  induction j with
  | zero =>
    intro hj t ht
    cases t with
    | zero => simp [ghostRun] at ht
    | succ t =>
      rw [ghostRun_succ ready r (sub _ (chain_mem hj))] at ht
      simp only [andF_eval, he, Bool.and_eq_true] at ht
      refine ⟨by omega, fun i hi => ?_⟩
      have : i = 0 := by omega
      subst this
      simpa using ht.1.2
  | succ j ih =>
    intro hj t ht
    cases t with
    | zero => simp [ghostRun] at ht
    | succ t =>
      rw [ghostRun_succ ready r (sub _ (chain_mem hj))] at ht
      simp only [andF_eval, he, Nat.add_one_ne_zero, if_false, ghostF_eval, Bool.and_eq_true] at ht
      obtain ⟨⟨_, now⟩, before⟩ := ht
      obtain ⟨lt, earlier⟩ := ih (by omega) t before
      refine ⟨by omega, fun i hi => ?_⟩
      rcases Nat.eq_zero_or_pos i with rfl | pos
      · simpa using now
      · have := earlier (i - 1) (by omega)
        have e : t - 1 - (i - 1) = t + 1 - 1 - i := by omega
        rwa [e] at this

/-- A condition that held, with reset high, on the `j + 1` edges up to `s`
    sets chain bit `j` after edge `s`. -/
theorem chain_set {obs : Observer} (ready : obs.ready = true) {p : AxiProbe}
    {base len : Nat} {cond : Formula} (sub : ∀ q ∈ p.chain base len cond, q ∈ obs)
    {E : Nat → Bool} (he : ∀ t, Formula.eval n (r.edge (ghostRun n obs r) t) cond = E t)
    {rst : String} (hr : signalValue n rst = some p.rst) :
    ∀ j, j < len → ∀ s, j ≤ s → (∀ i, i ≤ j → r.hi rst (s - i) = true ∧ E (s - i) = true) →
      ghostRun n obs r (s + 1) (base + j) = true := by
  intro j
  induction j with
  | zero =>
    intro hj s _ h
    rw [ghostRun_succ ready r (sub _ (chain_mem hj))]
    have := h 0 (Nat.le_refl 0)
    simp only [Nat.sub_zero] at this
    simp only [andF_eval, he, hiF_eval r hr, ↓reduceIte, constF_eval, this.1, this.2,
      Bool.and_self]
  | succ j ih =>
    intro hj s hs h
    rw [ghostRun_succ ready r (sub _ (chain_mem hj))]
    have now := h 0 (Nat.zero_le _)
    have before := ih (by omega) (s - 1) (by omega) fun i hi => by
      have := h (i + 1) (by omega)
      have e : s - 1 - i = s - (i + 1) := by omega
      rwa [e]
    have e : s - 1 + 1 = s := by omega
    rw [e] at before
    simp only [Nat.sub_zero] at now
    simp [andF_eval, he, hiF_eval r hr, ghostF_eval, before, now.1, now.2]


/-! ## The safety invariant beside an observer -/

theorem Certificate.inv_at {m : TransactionRefinement.Map} (c : Certificate n m) {r : Run n}
    (a : c.Admits r) : ∀ t, 1 ≤ t → Formula.eval n (r.edge noGhost t) c.inv = true :=
  r.invariant c.wf (G := 0) (obs := []) rfl (fun _ _ h => by simp at h) c.okLow c.okShift
    c.okHyp c.regs c.init c.step
    (by simpa [Formula.eval, Atom.eval, Sig.value, Run.edge] using a.start) a.env

theorem edge_ghosts (g : Nat → Nat → Bool) (t : Nat) :
    r.edge g t = { r.edge noGhost t with ghost := g t, ghost' := g (t + 1) } := rfl

end NetlistCheck.Symbolic
