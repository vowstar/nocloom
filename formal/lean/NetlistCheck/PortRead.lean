import NetlistCheck.SymbolicFifo

/-!
# Pairing accepted read addresses with final read transfers

A ghost FIFO records the ID at each accepted address. The initial, step and
goal obligations bind this queue to the netlist on every post-reset edge.
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

variable {n : Netlist}

/-! ## Proofs of a part -/

def lowF (rst : Nat) : Formula := .literal (.is (.now rst) 0)
def highF (rst : Nat) : Formula := .literal (.is (.now rst) 1)

/-- Every ghost bit below `G` is clear. -/
def ghostsClearF (G : Nat) : Formula := conjF ((List.range G).map fun g => .not (ghostF g))

/-- What the three obligations of a part give, with reset value `rst`, ghost
    bits below `G`, an invariant over the part's registers and the ghost bits,
    an assumption `env` on the values the part reads, and a goal: the
    invariant holds after a reset edge, every later edge keeps it, and it
    implies the goal. -/
structure PartProof (n : Netlist) (obs : Observer) (G rst : Nat) (inv env goal : Formula) :
    Prop where
  ready : obs.ready = true
  regs : Formula.regsOnly n inv = true
  wf : n.wf = true
  init : ∀ e : Edge, obs.steps n e →
    Formula.eval n e (andF (lowF rst) (ghostsClearF G)) = true →
    Formula.eval n e (Formula.shift inv) = true
  step : ∀ e : Edge, obs.steps n e →
    Formula.eval n e (andF inv (andF (highF rst) env)) = true →
    Formula.eval n e (Formula.shift inv) = true
  safe : ∀ e : Edge, obs.steps n e →
    Formula.eval n e (andF inv (andF (highF rst) env)) = true → Formula.eval n e goal = true

/-- The value of netlist value `i` before edge `t`. -/
def Run.val (r : Run n) (t i : Nat) : Nat := n.eval (r.inp t) (r.cur t) i

/-- Bit 0 of a value before edge `t`. -/
def Run.on (r : Run n) (t i : Nat) : Bool := (r.val t i).testBit 0

/-- Reset is low on the first edge and high on every later edge, and the
    values the part reads meet `env` on every later edge. -/
structure Started (r : Run n) (obs : Observer) (rst : Nat) (env : Formula) : Prop where
  low : r.val 0 rst = 0
  high : ∀ t, 1 ≤ t → r.val t rst = 1
  env : ∀ t, 1 ≤ t → Formula.eval n (r.edge (ghostRun n obs r) t) env = true

theorem ghostsClear_eval (r : Run n) (obs : Observer) (G : Nat) :
    Formula.eval n (r.edge (ghostRun n obs r) 0) (ghostsClearF G) = true := by
  rw [ghostsClearF, conjF_eval]
  intro f hf
  obtain ⟨g, _, rfl⟩ := List.mem_map.mp hf
  rw [notF_eval, ghostF_eval]
  rfl

theorem isF_eval (r : Run n) (g : Nat → Nat → Bool) (t i k : Nat) :
    Formula.eval n (r.edge g t) (.literal (.is (.now i) k)) = (r.val t i == k) := by
  simp [Formula.eval, BoolExpr.eval, Atom.eval, Sig.value, Run.edge, Run.val]

theorem bitF_eval (r : Run n) (g : Nat → Nat → Bool) (t i b : Nat) :
    Formula.eval n (r.edge g t) (.literal (.bit (.now i) b)) = (r.val t i).testBit b := by
  simp [Formula.eval, BoolExpr.eval, Atom.eval, Sig.value, Run.edge, Run.val]

/-- The goal of a proved part holds on every edge after the reset edge. -/
theorem PartProof.holds {obs : Observer} {G rst : Nat}
    {inv env goal : Formula} (p : PartProof n obs G rst inv env goal) (r : Run n)
    (s : Started r obs rst env) :
    ∀ t, 1 ≤ t → Formula.eval n (r.edge (ghostRun n obs r) t) goal = true := by
  have steps := fun t => ghostRun_steps p.ready r t
  have hyp : ∀ t, 1 ≤ t →
      Formula.eval n (r.edge (ghostRun n obs r) t) (andF (highF rst) env) = true := by
    intro t ht
    rw [andF_eval, highF, isF_eval, s.high t ht, s.env t ht]
    rfl
  have inv : ∀ t, 1 ≤ t → Formula.eval n (r.edge (ghostRun n obs r) t) inv = true := by
    intro t
    induction t with
    | zero => omega
    | succ t ih =>
      intro _
      rw [← Formula.shift_eval p.wf (r.follows (ghostRun n obs r) t) p.regs]
      rcases Nat.eq_zero_or_pos t with rfl | pos
      · apply p.init _ (steps 0)
        rw [andF_eval, lowF, isF_eval, s.low, ghostsClear_eval]
        rfl
      · apply p.step _ (steps t)
        rw [andF_eval, ih pos, hyp t pos]
        rfl
  intro t ht
  apply p.safe _ (steps t)
  rw [andF_eval, inv t ht, hyp t ht]
  rfl

/-! ## Values as bits -/

def valBits (n : Netlist) (i : Nat) : Bits := ⟨n.width i, fun b => .literal (.bit (.now i) b)⟩

theorem valBits_means (hwf : n.wf = true) {i : Nat} (hi : i < n.values.size) (r : Run n)
    (g : Nat → Nat → Bool) (t : Nat) : (valBits n i).Means n (r.edge g t) (r.val t i) :=
  ⟨eval_lt hwf _ _ hi, fun b _ => bitF_eval r g t i b⟩

/-- Value `i` read at a width given beside it. -/
def bitsOf (w i : Nat) : Bits := ⟨w, fun b => .literal (.bit (.now i) b)⟩

theorem bitsOf_means (hwf : n.wf = true) {w i : Nat} (hi : i < n.values.size)
    (hw : n.width i = w) (r : Run n) (g : Nat → Nat → Bool) (t : Nat) :
    (bitsOf w i).Means n (r.edge g t) (r.val t i) := by
  subst hw
  exact valBits_means hwf hi r g t

theorem getD_map_width {l : List Nat} {ws : List Nat} (h : ws = l.map n.width) {f : Nat}
    (hf : f < l.length) : n.width (l.getD f 0) = ws.getD f 0 := by
  subst h
  simp [List.getD_eq_getElem?_getD, List.getElem?_eq_getElem hf]

def onF (i : Nat) : Formula := .literal (.bit (.now i) 0)

theorem onF_eval (r : Run n) (g : Nat → Nat → Bool) (t i : Nat) :
    Formula.eval n (r.edge g t) (onF i) = r.on t i := bitF_eval r g t i 0

theorem impF_true (e : Edge) (f h : Formula) :
    Formula.eval n e (impF f h) = true ↔
      (Formula.eval n e f = true → Formula.eval n e h = true) := by
  rw [impF_eval]
  cases Formula.eval n e f <;> simp

theorem getD_mem {α : Type} (l : List α) (d : α) {i : Nat} (h : i < l.length) :
    l.getD i d ∈ l := by
  simp [List.getD_eq_getElem?_getD, List.getElem?_eq_getElem h]

/-! ## Pipe -/

theorem countB_split {X Y Z : Nat → Bool} (h : ∀ t, X t = (Y t || Z t))
    (apart : ∀ t, ¬ (Y t = true ∧ Z t = true)) : ∀ t, countB X t = countB Y t + countB Z t
  | 0 => rfl
  | t + 1 => by
    have ih := countB_split h apart t
    have := apart t
    rw [countB_succ, countB_succ, countB_succ, h t, ih]
    cases hy : Y t <;> cases hz : Z t <;> simp_all <;> omega

theorem countB_still {Z : Nat → Bool} {s : Nat} :
    ∀ t, s ≤ t → (∀ u, s ≤ u → u < t → Z u = false) → countB Z t = countB Z s := by
  intro t le
  induction le with
  | refl => intro _; rfl
  | step le ih =>
    rename_i m
    intro none
    rw [countB_succ, none m le (by omega), ih fun u h1 h2 => none u h1 (by omega)]
    simp

/-- The values of a pipe: the handshake and fields of its input and output,
    the number of words it may hold, and whether a word may pass from the
    input to the output on one edge while the pipe is empty. -/
structure PipeFace where
  rst : Nat
  inValid : Nat
  inReady : Nat
  outValid : Nat
  outReady : Nat
  inputs : List Nat
  outputs : List Nat
  depth : Nat
  through : Bool
  widths : List Nat
  /-- More values that are 1 when the pipe gives a word, such as a last mark. -/
  popAlso : List Nat := []
  deriving Repr, Inhabited

namespace PipeFace

variable (p : PipeFace)

def inField (f : Nat) : Nat := p.inputs.getD f 0
def outField (f : Nat) : Nat := p.outputs.getD f 0

/-- A ghost queue of the words inside the pipe. -/
def queue : Fifo := ⟨0, p.depth, p.widths⟩

def pushF : Formula := andF (highF p.rst) (andF (onF p.inValid) (onF p.inReady))
def popF : Formula :=
  andF (andF (highF p.rst) (andF (onF p.outValid) (onF p.outReady))) (conjF (p.popAlso.map onF))

/-- A word passes from the input to the output on this edge: the pipe takes
    and gives a word while the queue is empty. -/
def passF : Formula := andF (andF p.pushF p.popF) (.not (ghostF 0))

/-- The pipe stores a word, and gives a stored word. -/
def storeF : Formula := andF p.pushF (.not p.passF)
def loadF : Formula := andF p.popF (.not p.passF)

def vals (f b : Nat) : Formula := .literal (.bit (.now (p.inField f)) b)

def observer : Observer := p.queue.ghosts p.storeF p.loadF p.vals

/-- The oldest word of the ghost queue. -/
def head (f : Nat) : Bits :=
  ⟨p.queue.width f, fun b => ghostF (p.queue.bit 0 f b)⟩

/-- The pipe stores a word only while the queue has room. A stored word it
    gives is the oldest one. A word that passes on one edge leaves as it
    enters, and no word passes unless the pipe is of that kind. -/
def goal : Formula :=
  andF (andF (p.queue.okF p.storeF p.loadF)
      (impF p.loadF (conjF ((List.range p.outputs.length).map fun f =>
        sameF (bitsOf (p.widths.getD f 0) (p.outField f)) (p.head f)))))
    (andF (impF p.passF (conjF ((List.range p.outputs.length).map fun f =>
        sameF (bitsOf (p.widths.getD f 0) (p.outField f))
          (bitsOf (p.widths.getD f 0) (p.inField f)))))
      (if p.through then .const true else .not p.passF))

def valuesOk (n : Netlist) : Bool :=
  p.inputs.all (· < n.values.size) && p.outputs.all (· < n.values.size) &&
    p.inputs.length == p.outputs.length && decide (0 < p.depth) &&
    p.widths == p.inputs.map n.width && p.widths == p.outputs.map n.width

variable (r : Run n)

/-- The pipe takes a word on edge `t` after reset. -/
def push (t : Nat) : Bool := decide (1 ≤ t) && (r.on t p.inValid && r.on t p.inReady)

/-- The pipe gives a word on edge `t` after reset. -/
def pop (t : Nat) : Bool :=
  decide (1 ≤ t) && (r.on t p.outValid && r.on t p.outReady) && p.popAlso.all (r.on t)

/-- What the pipe obligations mean on a run. -/
structure Spec : Prop where
  /-- The word given on an edge is the word taken with the same number, with
      every field equal. It was taken on an earlier edge, or on the same edge
      if the pipe lets words pass. -/
  ordered : ∀ t, p.pop r t = true → ∃ s, s ≤ t ∧ (p.through = false → s < t) ∧
    p.push r s = true ∧ countB (p.push r) s = countB (p.pop r) t ∧
    ∀ f, f < p.outputs.length → r.val t (p.outField f) = r.val s (p.inField f)
  /-- The pipe never gives more words than it took and never holds more than
      `depth` words. -/
  bounded : ∀ t, countB (p.pop r) t ≤ countB (p.push r) t ∧
    countB (p.push r) t - countB (p.pop r) t ≤ p.depth

theorem gate_eval (g : Nat → Nat → Bool) (low : r.val 0 p.rst = 0)
    (high : ∀ t, 1 ≤ t → r.val t p.rst = 1) (t x y : Nat) :
    Formula.eval n (r.edge g t) (andF (highF p.rst) (andF (onF x) (onF y))) =
      (decide (1 ≤ t) && (r.on t x && r.on t y)) := by
  rw [andF_eval, andF_eval, onF_eval, onF_eval, highF, isF_eval]
  rcases Nat.eq_zero_or_pos t with rfl | pos
  · simp [low]
  · have one : 1 ≤ t := pos
    simp [high t pos, one]

theorem allOn_eval (g : Nat → Nat → Bool) (t : Nat) :
    ∀ l : List Nat, Formula.eval n (r.edge g t) (conjF (l.map onF)) = l.all (r.on t)
  | [] => rfl
  | i :: l => by
    have ih := allOn_eval g t l
    simp only [conjF, List.map_cons, List.foldr_cons] at ih ⊢
    rw [andF_eval, onF_eval, ih, List.all_cons]

/-- The proof may carry more ghost bits (`more`) and an assumption (`env`) on
    the values that the part reads. -/
theorem spec {G : Nat} {inv env : Formula} {more : Observer}
    (c : PartProof n (p.observer ++ more) G p.rst inv env p.goal)
    (ok : p.valuesOk n = true) (s : Started r (p.observer ++ more) p.rst env) :
    p.Spec r := by
  have g := c.holds r s
  simp only [valuesOk, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq, beq_iff_eq] at ok
  obtain ⟨⟨⟨⟨⟨okIn, okOut⟩, same⟩, dpos⟩, win⟩, wout⟩ := ok
  let gh := ghostRun n (p.observer ++ more) r
  -- The three kinds of edges, as the formulas see them.
  let B : Nat → Bool := fun t => p.push r t && p.pop r t && !gh t 0
  let P' : Nat → Bool := fun t => p.push r t && !B t
  let Q' : Nat → Bool := fun t => p.pop r t && !B t
  have hpush : ∀ t, Formula.eval n (r.edge gh t) p.pushF = p.push r t :=
    fun t => p.gate_eval r gh s.low s.high t _ _
  have hpop : ∀ t, Formula.eval n (r.edge gh t) p.popF = p.pop r t := by
    intro t
    rw [popF, andF_eval, p.gate_eval r gh s.low s.high t, allOn_eval]
    rfl
  have hb : ∀ t, Formula.eval n (r.edge gh t) p.passF = B t := by
    intro t
    rw [passF, andF_eval, andF_eval, notF_eval, ghostF_eval, hpush, hpop]
  have hp : ∀ t, Formula.eval n (r.edge gh t) p.storeF = P' t := by
    intro t
    rw [storeF, andF_eval, notF_eval, hpush, hb]
  have hq : ∀ t, Formula.eval n (r.edge gh t) p.loadF = Q' t := by
    intro t
    rw [loadF, andF_eval, notF_eval, hpop, hb]
  have parts : ∀ t, 1 ≤ t →
      (Formula.eval n (r.edge gh t) (p.queue.okF p.storeF p.loadF) = true ∧
        (Q' t = true → ∀ f, f < p.outputs.length → Formula.eval n (r.edge gh t)
          (sameF (bitsOf (p.widths.getD f 0) (p.outField f)) (p.head f)) = true)) ∧
      (B t = true → ∀ f, f < p.outputs.length → Formula.eval n (r.edge gh t)
          (sameF (bitsOf (p.widths.getD f 0) (p.outField f))
            (bitsOf (p.widths.getD f 0) (p.inField f))) = true) ∧
      (p.through = false → B t = false) := by
    intro t ht
    have gt := g t ht
    rw [goal, andF_eval, andF_eval, andF_eval, Bool.and_eq_true, Bool.and_eq_true,
      Bool.and_eq_true, impF_true, impF_true, hq, hb] at gt
    refine ⟨⟨gt.1.1, fun q f hf => ?_⟩, fun b f hf => ?_, fun off => ?_⟩
    · exact (conjF_eval _ _).mp (gt.1.2 q) _ (List.mem_map.mpr ⟨f, List.mem_range.mpr hf, rfl⟩)
    · exact (conjF_eval _ _).mp (gt.2.1 b) _ (List.mem_map.mpr ⟨f, List.mem_range.mpr hf, rfl⟩)
    · have last := gt.2.2
      rw [off] at last
      simp only [Bool.false_eq_true, if_false, notF_eval] at last
      rw [hb] at last
      simpa using last
  have zero : ∀ x : Nat → Bool, (x = p.push r ∨ x = p.pop r) → x 0 = false := by
    rintro x (rfl | rfl) <;> simp [push, pop]
  have holds : ∀ t, p.queue.Holds gh P' Q' (fun f s => r.val s (p.inField f)) t := by
    intro t
    induction t with
    | zero => exact Fifo.Holds.zero (fun _ => rfl)
    | succ t ih =>
      refine Fifo.Holds.succ r
        (fun x hx => ghostRun_succ c.ready r (List.mem_append_left more hx) t) (hp t) (hq t)
        (fun f b _ _ => bitF_eval r gh t _ b) ?_ ?_ dpos ih
      · intro qt
        rcases Nat.eq_zero_or_pos t with rfl | pos
        · simp [Q', zero _ (Or.inr rfl)] at qt
        · exact (Fifo.okF_holds r (hp t) (hq t) (parts t pos).1.1).1 qt
      · intro pt qt
        rcases Nat.eq_zero_or_pos t with rfl | pos
        · simp [P', zero _ (Or.inl rfl)] at pt
        · exact (Fifo.okF_holds r (hp t) (hq t) (parts t pos).1.1).2 pt qt
  have splitP := countB_split (X := p.push r) (Y := P') (Z := B)
    (fun t => by simp only [P', B]; cases p.push r t <;> cases p.pop r t <;> cases gh t 0 <;> rfl)
    (fun t => by simp only [P']; cases B t <;> simp)
  have splitQ := countB_split (X := p.pop r) (Y := Q') (Z := B)
    (fun t => by simp only [Q', B]; cases p.push r t <;> cases p.pop r t <;> cases gh t 0 <;> rfl)
    (fun t => by simp only [Q']; cases B t <;> simp)
  refine ⟨fun t pt => ?_, fun t => ?_⟩
  · have ht : 1 ≤ t := by
      rcases Nat.eq_zero_or_pos t with rfl | pos
      · simp [zero _ (Or.inr rfl)] at pt
      · exact pos
    have H := holds t
    have width : ∀ f, f < p.outputs.length → p.inField f < n.values.size ∧
        p.outField f < n.values.size :=
      fun f hf => ⟨okIn _ (getD_mem _ _ (by omega)), okOut _ (getD_mem _ _ hf)⟩
    cases bt : B t with
    | true =>
      -- The word passes on this edge: the queue is empty.
      have empty : gh t 0 = false := by
        simp only [B, Bool.and_eq_true, Bool.not_eq_true'] at bt
        exact bt.2
      have pushed : p.push r t = true := by
        simp only [B, Bool.and_eq_true] at bt
        exact bt.1.1
      have level : countB P' t = countB Q' t := by
        have v := H.valid 0 dpos
        rw [show p.queue.valid 0 = 0 from rfl, empty] at v
        have := H.le
        have : ¬ (0 < countB P' t - countB Q' t) := by simpa using v.symm
        omega
      refine ⟨t, Nat.le_refl _, fun off => ?_, pushed, by rw [splitP, splitQ, level],
        fun f hf => ?_⟩
      · rw [(parts t ht).2.2 off] at bt
        cases bt
      · exact (sameF_eval
          (bitsOf_means c.wf (width f hf).2 (getD_map_width wout hf) r gh t)
          (bitsOf_means c.wf (width f hf).1 (getD_map_width win (by omega)) r gh t)).mp
          ((parts t ht).2.1 bt f hf)
    | false =>
      have qt : Q' t = true := by simp [Q', pt, bt]
      have v0 := (Fifo.okF_holds r (hp t) (hq t) (parts t ht).1.1).1 qt
      rw [H.valid 0 dpos] at v0
      obtain ⟨s', lt, ps, cnt, bits⟩ := H.entry 0 (by simpa using v0)
      have pushed : p.push r s' = true := by
        simp only [P', Bool.and_eq_true] at ps
        exact ps.1
      -- No word passes between the edge that stored the word and this edge.
      have still : countB B t = countB B s' := by
        refine countB_still t (by omega) fun u su ut => ?_
        rcases Nat.eq_or_lt_of_le su with rfl | lt'
        · simp only [P', Bool.and_eq_true, Bool.not_eq_true'] at ps
          exact ps.2
        · have Hu := holds u
          have up : countB P' s' < countB P' u := countB_lt P' lt' ps
          have down : countB Q' u ≤ countB Q' t := countB_mono Q' (by omega)
          have vu := Hu.valid 0 dpos
          rw [show p.queue.valid 0 = 0 from rfl] at vu
          have : gh u 0 = true := by rw [vu]; simp; omega
          simp [B, this]
      refine ⟨s', by omega, fun _ => lt, pushed, by rw [splitP, splitQ, still]; omega,
        fun f hf => ?_⟩
      have hfi : f < p.inputs.length := by omega
      have wf' : p.queue.width f = n.width (p.inField f) :=
        (getD_map_width win hfi).symm
      refine (sameF_eval (bitsOf_means c.wf (width f hf).2 (getD_map_width wout hf) r gh t)
        ⟨?_, fun b hb => ?_⟩).mp ((parts t ht).1.2 qt f hf)
      · show r.val s' (p.inField f) < 2 ^ p.queue.width f
        rw [wf']
        exact eval_lt c.wf _ _ (width f hf).1
      · show Formula.eval n (r.edge gh t) (ghostF (p.queue.bit 0 f b)) = _
        rw [ghostF_eval]
        have wl : p.queue.widths.length = p.inputs.length := by
          show p.widths.length = _
          rw [win, List.length_map]
        exact bits f b (by omega) hb
  · have H := holds t
    have := H.le
    have := H.fits
    rw [splitP, splitQ]
    exact ⟨by omega, by simpa [queue] using (by omega : countB P' t + countB B t -
      (countB Q' t + countB B t) ≤ p.queue.depth)⟩

end PipeFace

/-! ## A bound on open reads of an AXI target port -/

/-- The read channels of a target port: the AR handshake with its length, the
    R handshake with its last mark, the width of the length and a bound. -/
structure ReadFace where
  rst : Nat
  arValid : Nat
  arReady : Nat
  arLen : Nat
  rValid : Nat
  rReady : Nat
  rLast : Nat
  lenWidth : Nat
  depth : Nat
  /-- The first ghost bit of this face. -/
  base : Nat := 0
  deriving Repr, Inhabited

namespace ReadFace

variable (a : ReadFace)

/-- A ghost queue of the lengths of the open reads, oldest first. -/
def queue : Fifo := ⟨a.base, a.depth, [a.lenWidth]⟩

/-- Ghost bit `b` of the count of beats that the oldest open read has got. -/
def beat (b : Nat) : Nat := a.base + a.queue.size + b

def pushF : Formula := andF (highF a.rst) (andF (onF a.arValid) (onF a.arReady))
def beatF : Formula := andF (highF a.rst) (andF (onF a.rValid) (onF a.rReady))
def popF : Formula := andF a.beatF (onF a.rLast)

def carry : Nat → Formula
  | 0 => .const true
  | b + 1 => andF (ghostF (a.beat b)) (carry b)

def observer : Observer :=
  a.queue.ghosts a.pushF a.popF (fun _ b => .literal (.bit (.now a.arLen) b)) ++
  (List.range a.lenWidth).map fun b =>
    (a.beat b, andF (highF a.rst) (.ite a.beatF
      (.ite (onF a.rLast) (.const false) (.gate .xor (ghostF (a.beat b)) (a.carry b)))
      (ghostF (a.beat b))))

/-- This beat is the last one of the oldest open read. -/
def lastF : Formula :=
  conjF ((List.range a.lenWidth).map fun b =>
    .gate .beq (ghostF (a.beat b)) (ghostF (a.queue.bit 0 0 b)))

/-- The target's side of the AXI rules: an R beat comes only while a read is
    open, and its last mark is set on beat number length + 1 and on no other. -/
def env : Formula :=
  impF a.beatF (andF (ghostF (a.queue.valid 0)) (.gate .beq (onF a.rLast) a.lastF))

end ReadFace

/-! ## The read channels of an initiator port, across the network -/

/-- The read address and read data channels of an initiator port as a pipe
    (`pipe`: AR with its ID goes in, the last R beat with its ID comes out),
    the read channels of the target port (`target`), the write address and
    write response handshakes of the target port, and the ghost bit that
    marks an open write there. The part is the whole network. -/
structure PortReadFace where
  pipe : PipeFace
  target : ReadFace
  awValid : Nat
  awReady : Nat
  bValid : Nat
  bReady : Nat
  flag : Nat
  /-- The valid and the length of every AR and AW channel of the initiators. -/
  singleValid : List Nat
  singleLen : List Nat
  deriving Repr, Inhabited

namespace PortReadFace

variable (a : PortReadFace)

def rst : Nat := a.pipe.rst

/-- The target port read and write observers. -/
def more : Observer :=
  a.target.observer ++
  [(a.flag, andF (highF a.pipe.rst) (.ite (andF (onF a.awValid) (onF a.awReady)) (.const true)
    (.ite (andF (onF a.bValid) (onF a.bReady)) (.const false) (ghostF a.flag))))]

def observer : Observer := a.pipe.observer ++ a.more
def goal : Formula := a.pipe.goal

/-- The initiators offer bursts of one beat only. -/
def singleF : Formula :=
  conjF ((a.singleValid.zip a.singleLen).map fun (v, l) =>
    impF (onF v) (.literal (.is (.now l) 0)))

/-- The assumptions: the target's side of the AXI rules, which are the read
    rules of `ReadFace.env` and a B only while a write is open, initiators
    that offer bursts of one beat only, and single-beat initiator requests. -/
def env : Formula :=
  andF (andF a.target.env (impF (onF a.bValid) (ghostF a.flag))) a.singleF

def valuesOk (n : Netlist) : Bool := a.pipe.valuesOk n

/-- The last R beat with number j answers the AR handshake with number j, with
    its ID, on a later edge. -/
def Spec (r : Run n) : Prop := a.pipe.Spec r

theorem spec (r : Run n) {G : Nat} {inv : Formula}
    (p : PartProof n a.observer G a.rst inv a.env a.goal) (ok : a.valuesOk n = true)
    (s : Started r a.observer a.rst a.env) : a.Spec r :=
  a.pipe.spec r p ok s

end PortReadFace

end NetlistCheck.Symbolic

namespace NetlistCheck.Symbolic

/-- An ID can pass from ARID, stay in a source register, or follow a mux selecting
    those words. Its selectors and clock enables are the only signals needed
    to track which address provided it. -/
inductive ReadIdPath where
  | address
  | saved (column : Nat)
  | mux (selector : Nat) (yes no : ReadIdPath)
  deriving Repr

structure ReadIdStorage where
  registers : List Nat
  writes : List ReadIdPath
  output : ReadIdPath
  base : Nat

namespace ReadIdStorage

variable (s : ReadIdStorage) (p : PipeFace)

/-- One bit says that queue entry i and a physical register took their ID from
    the same AR handshake. A fresh entry initially matches only the AR input. -/
def mark (i c : Nat) : Nat := s.base + i * s.registers.length + c

def tracks (s : ReadIdStorage) (i : Option Nat) : ReadIdPath → Formula
  | .address => .const i.isNone
  | .saved c => i.elim (.const false) fun j => ghostF (s.mark j c)
  | .mux v yes no => .ite (onF v) (s.tracks i yes) (s.tracks i no)

/-- Move the provenance of an entry with the queue and with the hardware
    register in the same step. Clearing all marks at reset needs no ID premise. -/
def update (i : Nat) (path : ReadIdPath) : Formula :=
  let cur := s.tracks (some i) path
  let up := if i + 1 < p.depth then s.tracks (some (i + 1)) path else .const false
  let fresh := s.tracks none path
  let above := p.queue.above i
  let valid := ghostF (p.queue.valid i)
  andF (highF p.rst) (.ite p.loadF
    (.ite p.storeF (.ite above up (.ite valid fresh cur)) (.ite above up cur))
    (.ite p.storeF (.ite valid cur (.ite (p.queue.below i) fresh cur)) cur))

def observer : Observer :=
  (List.range p.depth).flatMap fun i => s.writes.zipIdx.map fun (path, c) =>
    (s.mark i c, s.update p i path)

/-- Each set provenance bit relates the actual ID in a register to the actual
    ARID in that queue entry. Lean checks this data invariant on the netlist. -/
def relation : Formula :=
  conjF ((List.range p.depth).flatMap fun i => s.registers.zipIdx.map fun (v, c) =>
    impF (ghostF (s.mark i c)) (sameF (bitsOf (p.queue.width 0) v)
      ⟨p.queue.width 0, fun b => ghostF (p.queue.bit i 0 b)⟩))

end ReadIdStorage
end NetlistCheck.Symbolic
