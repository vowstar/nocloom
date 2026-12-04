import NetlistCheck.SymbolicSpec

/-!
# Ghost queues

A `Fifo` is a queue of ghost bits that runs beside the circuit: `depth` valid
bits, then the entries, each a list of fields. A push writes the pushed values
behind the last valid entry, a pop shifts every entry down by one. When the
queue never pops while empty and never pushes while full, entry `i` holds the
values of the push numbered `pops + i`, where `pops` counts the pops so far.
This pairs each pop with its own push, which is what the port specification
needs once several transactions are open at a time.
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

variable {n : Netlist}

/-- Number of edges before `t` where `e` holds. -/
def countB (e : Nat → Bool) : Nat → Nat
  | 0 => 0
  | t + 1 => countB e t + if e t then 1 else 0

theorem countB_mono (e : Nat → Bool) {s t : Nat} (h : s ≤ t) : countB e s ≤ countB e t := by
  induction h with
  | refl => exact Nat.le_refl _
  | step _ ih => exact Nat.le_trans ih (by simp only [countB]; omega)

theorem countB_lt (e : Nat → Bool) {s t : Nat} (lt : s < t) (hs : e s = true) :
    countB e s < countB e t := by
  have : countB e (s + 1) = countB e s + 1 := by simp [countB, hs]
  have := countB_mono e (show s + 1 ≤ t by omega)
  omega

/-- Two events with the same count are the same edge. -/
theorem countB_inj (e : Nat → Bool) {s s' : Nat} (hs : e s = true) (hs' : e s' = true)
    (h : countB e s = countB e s') : s = s' := by
  rcases Nat.lt_trichotomy s s' with lt | eq | gt
  · exact absurd h (Nat.ne_of_lt (countB_lt e lt hs))
  · exact eq
  · exact absurd h.symm (Nat.ne_of_lt (countB_lt e gt hs'))

theorem countB_succ (e : Nat → Bool) (t : Nat) :
    countB e (t + 1) = countB e t + if e t then 1 else 0 := rfl

/-- A count that passes `j` between `t` and `t'` had an event numbered `j`. -/
theorem countB_cross (e : Nat → Bool) {j t : Nat} (lo : countB e t ≤ j) :
    ∀ t', t ≤ t' → j < countB e t' → ∃ u, t ≤ u ∧ u < t' ∧ e u = true ∧ countB e u = j
  | 0, ht, hj => by
    have : t = 0 := by omega
    subst this
    simp [countB] at hj
  | t' + 1, ht, hj => by
    rcases Nat.lt_or_ge j (countB e t') with lt | ge
    · rcases Nat.eq_or_lt_of_le ht with eq | lt'
      · subst eq
        have := countB_mono e (Nat.le_succ t')
        omega
      · obtain ⟨u, h1, h2, h3, h4⟩ := countB_cross e lo t' (by omega) lt
        exact ⟨u, h1, by omega, h3, h4⟩
    · rw [countB_succ] at hj
      cases he : e t'
      · simp [he] at hj
        omega
      · simp [he] at hj
        refine ⟨t', ?_, by omega, he, by omega⟩
        rcases Nat.lt_or_ge t' t with lt | ge'
        · have e1 : t = t' + 1 := by omega
          subst e1
          have := countB_succ e t'
          simp [he] at this
          omega
        · exact ge'

section Select

open Classical

/-- Item `j` of `P` has its flag set. -/
noncomputable def flagged (P hit : Nat → Bool) (j : Nat) : Bool :=
  decide (∃ s, P s = true ∧ countB P s = j ∧ hit s = true)

/-- Flagged items among the first `j`. -/
noncomputable def flaggedBelow (P hit : Nat → Bool) : Nat → Nat
  | 0 => 0
  | j + 1 => flaggedBelow P hit j + if flagged P hit j then 1 else 0

theorem flagged_at {P hit : Nat → Bool} {s : Nat} (hs : P s = true) :
    flagged P hit (countB P s) = hit s := by
  unfold flagged
  cases hh : hit s
  · apply decide_eq_false
    rintro ⟨s', ps', cs', hs'⟩
    have := countB_inj P ps' hs cs'
    subst this
    rw [hh] at hs'
    exact absurd hs' (by decide)
  · exact decide_eq_true ⟨s, hs, rfl, hh⟩

theorem flagged_count (P hit : Nat → Bool) :
    ∀ t, countB (fun v => P v && hit v) t = flaggedBelow P hit (countB P t)
  | 0 => rfl
  | t + 1 => by
    rw [countB_succ, countB_succ P, flagged_count P hit t]
    cases hp : P t
    · simp
    · simp only [Bool.true_and, if_true, flaggedBelow, flagged_at hp]

/-- Items arrive on `P`, each with a flag `hit`, and are taken in order on
    `T`. When the take of each item is a `Q` event exactly for a flagged item,
    the `Q` events count the flagged items: the take of item `j` sees as many
    `Q` events before it as there are flagged items before item `j`. -/
theorem select_count {P hit T Q : Nat → Bool}
    (take : ∀ u, T u = true → ∃ s, P s = true ∧ countB P s = countB T u ∧ Q u = hit s)
    (only : ∀ u, Q u = true → T u = true) :
    ∀ t, countB Q t = flaggedBelow P hit (countB T t)
  | 0 => rfl
  | t + 1 => by
    rw [countB_succ, countB_succ T, select_count take only t]
    cases ht : T t
    · have : Q t = false := by
        cases hq : Q t
        · rfl
        · rw [only t hq] at ht
          exact absurd ht (by decide)
      simp [this]
    · obtain ⟨s, ps, cs, qs⟩ := take t ht
      have fl := flagged_at (hit := hit) ps
      rw [cs] at fl
      simp only [if_true, flaggedBelow, qs, fl]

end Select

/-- A condition that never holds on more than `b` edges after `t`, for entries
    that are only popped: every pushed entry is popped within `d * (b + 1)`
    edges, by the pop with its own number. -/
theorem arrives_of {P Q : Nat → Bool} {b d : Nat}
    (pop : ∀ t, Q t = true → countB Q t < countB P t)
    (fits : ∀ t, countB P t - countB Q t ≤ d)
    (brief : ∀ t, 1 ≤ t → ∃ i, i ≤ b ∧
      (decide (countB Q (t + i) < countB P (t + i)) && !Q (t + i)) = false) :
    ∀ s, P s = true →
      ∃ u, s < u ∧ u ≤ s + d * (b + 1) ∧ Q u = true ∧ countB Q u = countB P s := by
  intro s ps
  have le : ∀ t, countB Q t ≤ countB P t := by
    intro t
    induction t with
    | zero => exact Nat.le_refl 0
    | succ t ih =>
      rw [countB_succ, countB_succ P]
      cases hq : Q t
      · simp only [Bool.false_eq_true, if_false]
        omega
      · have := pop t hq
        simp only [if_true]
        split <;> omega
  have L : ∀ m t, 1 ≤ t → countB Q t ≤ countB P s → countB P s < countB P t →
      countB P s - countB Q t < m →
      ∃ u, t ≤ u ∧ u < t + m * (b + 1) ∧ Q u = true ∧ countB Q u = countB P s := by
    intro m
    induction m with
    | zero => intro t _ _ _ h; omega
    | succ m ih =>
      intro t ht lo hi hm
      obtain ⟨i, hib, off⟩ := brief t ht
      rcases Nat.lt_or_ge (countB P s) (countB Q (t + i)) with past | notyet
      · obtain ⟨u, h1, h2, h3, h4⟩ := countB_cross Q lo (t + i) (by omega) past
        refine ⟨u, h1, ?_, h3, h4⟩
        have : t + i ≤ t + (m + 1) * (b + 1) := by
          have := Nat.mul_le_mul_right (b + 1) (show 1 ≤ m + 1 by omega)
          omega
        omega
      · have grow := countB_mono P (show t ≤ t + i by omega)
        have nonempty : countB Q (t + i) < countB P (t + i) := by omega
        simp only [decide_eq_true nonempty, Bool.true_and, Bool.not_eq_false'] at off
        rcases Nat.eq_or_lt_of_le notyet with eq | lt
        · exact ⟨t + i, by omega, by
            have := Nat.mul_le_mul_right (b + 1) (show 1 ≤ m + 1 by omega)
            omega, off, eq⟩
        · have next : countB Q (t + i + 1) = countB Q (t + i) + 1 := by
            simp [countB_succ, off]
          have mono := countB_mono Q (show t ≤ t + i by omega)
          obtain ⟨u, h1, h2, h3, h4⟩ := ih (t + i + 1) (by omega) (by omega)
            (Nat.lt_of_lt_of_le hi (countB_mono P (by omega))) (by omega)
          refine ⟨u, by omega, ?_, h3, h4⟩
          have : t + i + 1 + m * (b + 1) ≤ t + (m + 1) * (b + 1) := by
            rw [Nat.add_mul, Nat.one_mul]
            omega
          omega
  have cP : countB P (s + 1) = countB P s + 1 := by simp [countB_succ, ps]
  have lo : countB Q (s + 1) ≤ countB P s := by
    rw [countB_succ]
    cases hq : Q s
    · simp only [Bool.false_eq_true, if_false]
      exact le s
    · have := pop s hq
      simp only [if_true]
      omega
  have fit := fits (s + 1)
  obtain ⟨u, h1, h2, h3, h4⟩ := L d (s + 1) (by omega) lo (by omega) (by omega)
  refine ⟨u, by omega, by omega, h3, h4⟩

structure Fifo where
  base : Nat
  depth : Nat
  widths : List Nat
  deriving DecidableEq, Repr, Inhabited

namespace Fifo

variable (q : Fifo)

def total : Nat := q.widths.sum
def offset (f : Nat) : Nat := (q.widths.take f).sum
def width (f : Nat) : Nat := q.widths.getD f 0
def valid (i : Nat) : Nat := q.base + i
def bit (i f b : Nat) : Nat := q.base + q.depth + i * q.total + q.offset f + b
def size : Nat := q.depth + q.depth * q.total

def below (i : Nat) : Formula := if i = 0 then .const true else ghostF (q.valid (i - 1))
def above (i : Nat) : Formula := if i + 1 < q.depth then ghostF (q.valid (i + 1)) else .const false
def up (i f b : Nat) : Formula :=
  if i + 1 < q.depth then ghostF (q.bit (i + 1) f b) else .const false

def validF (push pop : Formula) (i : Nat) : Formula :=
  .ite pop (.ite push (ghostF (q.valid i)) (q.above i))
    (.ite push (orF (ghostF (q.valid i)) (q.below i)) (ghostF (q.valid i)))

def entryF (push pop x : Formula) (i f b : Nat) : Formula :=
  let cur := ghostF (q.bit i f b)
  .ite pop (.ite push (.ite (q.above i) (q.up i f b) (.ite (ghostF (q.valid i)) x cur))
      (.ite (q.above i) (q.up i f b) cur))
    (.ite push (.ite (ghostF (q.valid i)) cur (.ite (q.below i) x cur)) cur)

/-- The ghost bits of the queue and their update formulas. `vals f b` is bit
    `b` of the pushed value of field `f`. -/
def ghosts (push pop : Formula) (vals : Nat → Nat → Formula) : Observer :=
  (List.range q.depth).map (fun i => (q.valid i, q.validF push pop i)) ++
  (List.range q.depth).flatMap fun i =>
    (List.range q.widths.length).flatMap fun f =>
      let v := vals f
      (List.range (q.width f)).map fun b => (q.bit i f b, q.entryF push pop (v b) i f b)

/-- The queue as the circuit sees it on an edge: empty when popping, full when
    pushing without a pop. -/
def okF (push pop : Formula) : Formula :=
  andF (.not (andF pop (.not (ghostF (q.valid 0)))))
    (.not (andF (andF push (.not pop)) (ghostF (q.valid (q.depth - 1)))))

end Fifo


namespace Fifo

variable {q : Fifo} (r : Run n)

theorem ghosts_valid_mem {push pop : Formula} {vals : Nat → Nat → Formula} {i : Nat}
    (hi : i < q.depth) : (q.valid i, q.validF push pop i) ∈ q.ghosts push pop vals :=
  List.mem_append_left _ (List.mem_map.mpr ⟨i, List.mem_range.mpr hi, rfl⟩)

theorem ghosts_bit_mem {push pop : Formula} {vals : Nat → Nat → Formula} {i f b : Nat}
    (hi : i < q.depth) (hf : f < q.widths.length) (hb : b < q.width f) :
    (q.bit i f b, q.entryF push pop (vals f b) i f b) ∈ q.ghosts push pop vals :=
  List.mem_append_right _ (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi,
    List.mem_flatMap.mpr ⟨f, List.mem_range.mpr hf,
      List.mem_map.mpr ⟨b, List.mem_range.mpr hb, rfl⟩⟩⟩)

/-- What the queue holds before edge `t`: the valid bits say how many entries,
    and entry `i` holds the values of push number `pops + i`. -/
structure Holds (g : Nat → Nat → Bool) (P Q : Nat → Bool) (V : Nat → Nat → Nat) (t : Nat) :
    Prop where
  le : countB Q t ≤ countB P t
  fits : countB P t - countB Q t ≤ q.depth
  valid : ∀ i, i < q.depth → g t (q.valid i) = decide (i < countB P t - countB Q t)
  entry : ∀ i, i < countB P t - countB Q t → ∃ s, s < t ∧ P s = true ∧
    countB P s = countB Q t + i ∧
    ∀ f b, f < q.widths.length → b < q.width f → g t (q.bit i f b) = (V f s).testBit b

theorem below_eval (g : Nat → Nat → Bool) (t i : Nat) :
    Formula.eval n (r.edge g t) (q.below i) = if i = 0 then true else g t (q.valid (i - 1)) := by
  unfold below
  split
  · rfl
  · exact ghostF_eval r g t _

theorem above_eval (g : Nat → Nat → Bool) (t i : Nat) :
    Formula.eval n (r.edge g t) (q.above i) =
      if i + 1 < q.depth then g t (q.valid (i + 1)) else false := by
  unfold above
  split
  · exact ghostF_eval r g t _
  · rfl

theorem up_eval (g : Nat → Nat → Bool) (t i f b : Nat) :
    Formula.eval n (r.edge g t) (q.up i f b) =
      if i + 1 < q.depth then g t (q.bit (i + 1) f b) else false := by
  unfold up
  split
  · exact ghostF_eval r g t _
  · rfl

theorem validF_eval (g : Nat → Nat → Bool) (t i : Nat) {push pop : Formula} {P Q : Bool}
    (hp : Formula.eval n (r.edge g t) push = P) (hq : Formula.eval n (r.edge g t) pop = Q) :
    Formula.eval n (r.edge g t) (q.validF push pop i) =
      if Q then
        (if P then g t (q.valid i) else if i + 1 < q.depth then g t (q.valid (i + 1)) else false)
      else (if P then (g t (q.valid i) || if i = 0 then true else g t (q.valid (i - 1)))
        else g t (q.valid i)) := by
  simp only [validF, iteF_eval, orF_eval, ghostF_eval, hp, hq, above_eval, below_eval]
  cases P <;> cases Q <;> rfl

theorem entryF_eval (g : Nat → Nat → Bool) (t i f b : Nat) {push pop x : Formula} {P Q X : Bool}
    (hp : Formula.eval n (r.edge g t) push = P) (hq : Formula.eval n (r.edge g t) pop = Q)
    (hx : Formula.eval n (r.edge g t) x = X) :
    Formula.eval n (r.edge g t) (q.entryF push pop x i f b) =
      let above := if i + 1 < q.depth then g t (q.valid (i + 1)) else false
      let up := if i + 1 < q.depth then g t (q.bit (i + 1) f b) else false
      let cur := g t (q.bit i f b)
      let v := g t (q.valid i)
      bif Q then (bif P then (bif above then up else bif v then X else cur)
        else bif above then up else cur)
      else (bif P then (bif v then cur else bif (if i = 0 then true else g t (q.valid (i - 1)))
        then X else cur) else cur) := by
  simp only [entryF, iteF_eval, ghostF_eval, hp, hq, hx, above_eval, below_eval, up_eval]

theorem Holds.zero {g : Nat → Nat → Bool} (clear : ∀ x, g 0 x = false) {P Q : Nat → Bool}
    {V : Nat → Nat → Nat} : q.Holds g P Q V 0 :=
  ⟨by simp [countB], by simp [countB], fun i _ => by simp [clear, countB],
    fun i hi => by simp [countB] at hi⟩

/-- One edge of the queue: the update formulas, the pushed values and a push
    and pop that fit carry `Holds` from `t` to `t + 1`. -/
theorem Holds.succ {g : Nat → Nat → Bool} {push pop : Formula} {vals : Nat → Nat → Formula}
    {P Q : Nat → Bool} {V : Nat → Nat → Nat} {t : Nat}
    (upd : ∀ x ∈ q.ghosts push pop vals, g (t + 1) x.1 = Formula.eval n (r.edge g t) x.2)
    (hp : Formula.eval n (r.edge g t) push = P t) (hq : Formula.eval n (r.edge g t) pop = Q t)
    (hv : ∀ f b, f < q.widths.length → b < q.width f →
      Formula.eval n (r.edge g t) (vals f b) = (V f t).testBit b)
    (empty : Q t = true → g t (q.valid 0) = true)
    (full : P t = true → Q t = false → g t (q.valid (q.depth - 1)) = false)
    (dpos : 0 < q.depth) (h : q.Holds g P Q V t) : q.Holds g P Q V (t + 1) := by
    obtain ⟨le, fits, valid, entry⟩ := h
    have vstep : ∀ i, i < q.depth → g (t + 1) (q.valid i) =
        if Q t then
          (if P t then g t (q.valid i)
            else if i + 1 < q.depth then g t (q.valid (i + 1)) else false)
        else (if P t then (g t (q.valid i) || if i = 0 then true else g t (q.valid (i - 1)))
          else g t (q.valid i)) := fun i hi =>
      (upd _ (ghosts_valid_mem hi)).trans
        (validF_eval r g t i hp hq)
    have estep : ∀ i f b, i < q.depth → f < q.widths.length → b < q.width f →
        g (t + 1) (q.bit i f b) =
          bif Q t then (bif P t then
              (bif (if i + 1 < q.depth then g t (q.valid (i + 1)) else false) then
                (if i + 1 < q.depth then g t (q.bit (i + 1) f b) else false)
              else bif g t (q.valid i) then (V f t).testBit b else g t (q.bit i f b))
            else bif (if i + 1 < q.depth then g t (q.valid (i + 1)) else false) then
              (if i + 1 < q.depth then g t (q.bit (i + 1) f b) else false) else g t (q.bit i f b))
          else (bif P t then (bif g t (q.valid i) then g t (q.bit i f b)
              else bif (if i = 0 then true else g t (q.valid (i - 1))) then (V f t).testBit b
              else g t (q.bit i f b)) else g t (q.bit i f b)) := fun i f b hi hf hb =>
      (upd _ (ghosts_bit_mem hi hf hb)).trans
        (entryF_eval r g t i f b hp hq (hv f b hf hb))
    have vt : ∀ j, j < q.depth → g t (q.valid j) =
        decide (j < countB P t - countB Q t) := valid
    have cP : countB P (t + 1) = countB P t + if P t then 1 else 0 := rfl
    have cQ : countB Q (t + 1) = countB Q t + if Q t then 1 else 0 := rfl
    have nonempty : Q t = true → 0 < countB P t - countB Q t := fun h => by
      have := empty h
      rw [vt 0 dpos] at this
      exact of_decide_eq_true this
    have room : P t = true → Q t = false → countB P t - countB Q t < q.depth := fun h h' => by
      have := full h h'
      rw [vt (q.depth - 1) (by omega)] at this
      have := of_decide_eq_false this
      omega
    have vt' : ∀ j, j < countB P t - countB Q t → g t (q.valid j) = true := fun j hj =>
      (vt j (by omega)).trans (decide_eq_true hj)
    have vf : ∀ j, j < q.depth → countB P t - countB Q t ≤ j → g t (q.valid j) = false :=
      fun j hj hge => (vt j hj).trans (decide_eq_false (by omega))
    cases hP : P t <;> cases hQ : Q t
    · -- neither
      have c1 : countB P (t + 1) = countB P t := by simp [cP, hP]
      have c2 : countB Q (t + 1) = countB Q t := by simp [cQ, hQ]
      refine ⟨by omega, by omega, fun i hi => ?_, fun i hi => ?_⟩
      · rw [vstep i hi, hP, hQ, c1, c2, vt i hi]
        rfl
      · rw [c1, c2] at hi
        rw [c2]
        obtain ⟨s, hs, ps, cs, bits⟩ := entry i hi
        refine ⟨s, by omega, ps, cs, fun f b hf hb => ?_⟩
        rw [estep i f b (by omega) hf hb, hP, hQ]
        exact bits f b hf hb
    · -- pop only
      have ne := nonempty hQ
      have c1 : countB P (t + 1) = countB P t := by simp [cP, hP]
      have c2 : countB Q (t + 1) = countB Q t + 1 := by simp [cQ, hQ]
      refine ⟨by omega, by omega, fun i hi => ?_, fun i hi => ?_⟩
      · rw [vstep i hi, hP, hQ, c1, c2]
        simp only [if_true, Bool.false_eq_true, if_false]
        split
        · rw [vt (i + 1) ‹_›]
          exact decide_eq_decide.mpr (by omega)
        · exact (decide_eq_false (by omega)).symm
      · rw [c1, c2] at hi
        rw [c2]
        obtain ⟨s, hs, ps, cs, bits⟩ := entry (i + 1) (by omega)
        refine ⟨s, by omega, ps, by omega, fun f b hf hb => ?_⟩
        have hi1 : i + 1 < q.depth := by omega
        rw [estep i f b (by omega) hf hb, hP, hQ]
        simp only [cond_true, cond_false, if_pos hi1, vt' (i + 1) (by omega)]
        exact bits f b hf hb
    · -- push only
      have rm := room hP hQ
      have c1 : countB P (t + 1) = countB P t + 1 := by simp [cP, hP]
      have c2 : countB Q (t + 1) = countB Q t := by simp [cQ, hQ]
      refine ⟨by omega, by omega, fun i hi => ?_, fun i hi => ?_⟩
      · rw [vstep i hi, hP, hQ, c1, c2]
        simp only [Bool.false_eq_true, if_false, if_true]
        rw [vt i hi]
        split
        · rename_i h0
          subst h0
          simp only [Bool.or_true]
          exact (decide_eq_true (by omega)).symm
        · rw [vt (i - 1) (by omega)]
          apply Bool.eq_iff_iff.mpr
          simp only [Bool.or_eq_true, decide_eq_true_eq]
          omega
      · rw [c1, c2] at hi
        rw [c2]
        by_cases old : i < countB P t - countB Q t
        · obtain ⟨s, hs, ps, cs, bits⟩ := entry i old
          refine ⟨s, by omega, ps, cs, fun f b hf hb => ?_⟩
          rw [estep i f b (by omega) hf hb, hP, hQ]
          simp only [cond_true, cond_false, vt' i old]
          exact bits f b hf hb
        · have hi' : i = countB P t - countB Q t := by omega
          refine ⟨t, by omega, hP, by omega, fun f b hf hb => ?_⟩
          rw [estep i f b (by omega) hf hb, hP, hQ]
          simp only [cond_true, cond_false, vf i (by omega) (by omega)]
          split
          · rfl
          · rw [vt' (i - 1) (by omega)]
            rfl
    · -- push and pop
      have ne := nonempty hQ
      have c1 : countB P (t + 1) = countB P t + 1 := by simp [cP, hP]
      have c2 : countB Q (t + 1) = countB Q t + 1 := by simp [cQ, hQ]
      refine ⟨by omega, by omega, fun i hi => ?_, fun i hi => ?_⟩
      · rw [vstep i hi, hP, hQ, c1, c2, vt i hi]
        simp only [if_true]
        exact decide_eq_decide.mpr (by omega)
      · rw [c1, c2] at hi
        rw [c2]
        by_cases more : i + 1 < countB P t - countB Q t
        · obtain ⟨s, hs, ps, cs, bits⟩ := entry (i + 1) more
          refine ⟨s, by omega, ps, by omega, fun f b hf hb => ?_⟩
          have hi1 : i + 1 < q.depth := by omega
          rw [estep i f b (by omega) hf hb, hP, hQ]
          simp only [cond_true, if_pos hi1, vt' (i + 1) more]
          exact bits f b hf hb
        · have hi' : i + 1 = countB P t - countB Q t := by omega
          refine ⟨t, by omega, hP, by omega, fun f b hf hb => ?_⟩
          rw [estep i f b (by omega) hf hb, hP, hQ]
          have above : (if i + 1 < q.depth then g t (q.valid (i + 1)) else false) = false := by
            split
            · exact vf (i + 1) ‹_› (by omega)
            · rfl
          simp only [cond_true, above, cond_false, vt' i (by omega)]

theorem okF_holds {g : Nat → Nat → Bool} {t : Nat} {push pop : Formula} {P Q : Bool}
    (hp : Formula.eval n (r.edge g t) push = P) (hq : Formula.eval n (r.edge g t) pop = Q)
    (h : Formula.eval n (r.edge g t) (q.okF push pop) = true) :
    (Q = true → g t (q.valid 0) = true) ∧
      (P = true → Q = false → g t (q.valid (q.depth - 1)) = false) := by
  simp only [okF, andF_eval, notF_eval, ghostF_eval, hp, hq, Bool.and_eq_true,
    Bool.not_eq_true'] at h
  refine ⟨fun hQ => ?_, fun hP hQ => ?_⟩
  · subst hQ
    cases hv : g t (q.valid 0)
    · simp [hv] at h
    · rfl
  · subst hP hQ
    cases hv : g t (q.valid (q.depth - 1))
    · rfl
    · simp [hv] at h

end Fifo

/-- A chain whose last bit never meets its condition again keeps the
    condition from holding on more than `len` edges in a row. -/
theorem brief_of_chain (r : Run n) {obs : Observer} (ready : obs.ready = true) {p : AxiProbe}
    {base len : Nat} (lenPos : 0 < len) {cond : Formula}
    (sub : ∀ q ∈ p.chain base len cond, q ∈ obs) {E : Nat → Bool}
    (he : ∀ t, Formula.eval n (r.edge (ghostRun n obs r) t) cond = E t) {rst : String}
    (hr : signalValue n rst = some p.rst) (high : ∀ t, 1 ≤ t → r.hi rst t = true)
    (never : ∀ t, 1 ≤ t → ¬ (E t = true ∧ ghostRun n obs r t (base + len - 1) = true)) :
    ∀ t, 1 ≤ t → ∃ i, i ≤ len ∧ E (t + i) = false := by
  intro t ht
  apply Classical.byContradiction
  intro none
  have all : ∀ i, i ≤ len → E (t + i) = true := by
    intro i hi
    cases hs : E (t + i)
    · exact absurd ⟨i, hi, hs⟩ none
    · rfl
  have set := chain_set r ready sub he hr (len - 1) (by omega) (t + len - 1) (by omega)
    (fun i hi => ⟨high _ (by omega), by
      have := all (len - 1 - i) (by omega)
      rwa [show t + (len - 1 - i) = t + len - 1 - i by omega] at this⟩)
  rw [show t + len - 1 + 1 = t + len by omega, show base + (len - 1) = base + len - 1 by omega]
    at set
  exact never (t + len) (by omega) ⟨all len (Nat.le_refl _), set⟩

end NetlistCheck.Symbolic
