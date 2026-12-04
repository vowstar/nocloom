/-
TargetOrder: model-layer proof of same-ID response ordering from `ahead` counts,
compact row-table lifecycle (ownership / ordering / native tail / delayed credit release),
dual-direction shared pools, keyed admission counters, and non-interleaving global rank
(`src/core/axi4_compact_outlet.cpp`, `src/core/axi4_outlet.cpp`, and `src/core/axi4_upsize.cpp`).

Scope: this module proves the ordering algorithm at the abstract model level for one target ID
stream in one direction, proves fixed-width `BitVec w` arithmetic refinement (non-overflow
and non-underflow) for any capacity `K` and width `w` satisfying `K ≤ 2 ^ w` (including
`K = 2, 12, 16, 32, 64, 128`), and extends the model to the compact shared-row lifecycle
with separated ownership (`valid`), ordering (`order_done`), native tail buffering (`native_done`),
delayed credit release, dual-direction simultaneous admission, `native_offset` matching,
keyed admission counters, and non-interleaving global rank.
-/
namespace TargetOrder

/-- Per-ID slot state across `K` slots, with ghost arrival sequence numbers `seq` and `next`. -/
structure State (K : Nat) where
  valid : Fin K → Bool
  ahead : Fin K → Nat
  seq : Fin K → Nat
  next : Nat

/-- Count of indices `j < n` where `p j = true`. -/
def countBelow {K : Nat} (p : Fin K → Bool) : (n : Nat) → n ≤ K → Nat
  | 0, _ => 0
  | n + 1, h =>
      countBelow p n (Nat.le_of_succ_le h) + (if p ⟨n, h⟩ then 1 else 0)

/-- Number of live slots for this ID. -/
def liveCount {K : Nat} (v : Fin K → Bool) : Nat :=
  countBelow v K (Nat.le_refl K)

theorem countBelow_le {K : Nat} (p : Fin K → Bool) :
    ∀ (n : Nat) (h : n ≤ K), countBelow p n h ≤ n
  | 0, _ => Nat.le_refl 0
  | n + 1, h => by
      unfold countBelow
      have ih := countBelow_le p n (Nat.le_of_succ_le h)
      cases p ⟨n, h⟩ <;> simp <;> omega

/-- The live entry count never exceeds capacity `K`. -/
theorem liveCount_le_cap {K : Nat} (v : Fin K → Bool) : liveCount v ≤ K :=
  countBelow_le v K (Nat.le_refl K)

theorem countBelow_false {K : Nat} :
    ∀ (n : Nat) (h : n ≤ K), countBelow (fun (_ : Fin K) => false) n h = 0
  | 0, _ => rfl
  | n + 1, h => by
      unfold countBelow
      rw [countBelow_false n (Nat.le_of_succ_le h)]
      rfl

theorem countBelow_mono {K : Nat} (p q : Fin K → Bool)
    (hpq : ∀ i, p i = true → q i = true) :
    ∀ (n : Nat) (h : n ≤ K), countBelow p n h ≤ countBelow q n h
  | 0, _ => Nat.le_refl 0
  | n + 1, h => by
      unfold countBelow
      have ih := countBelow_mono p q hpq n (Nat.le_of_succ_le h)
      cases hp : p ⟨n, h⟩
      · cases q ⟨n, h⟩ <;> simp <;> omega
      · have hq := hpq ⟨n, h⟩ hp
        simp [hq]
        omega

theorem countBelow_disjoint_add {K : Nat} (p q : Fin K → Bool)
    (hdisj : ∀ i, p i = true → q i = false) :
    ∀ (n : Nat) (h : n ≤ K),
      countBelow (fun i => p i || q i) n h = countBelow p n h + countBelow q n h
  | 0, _ => rfl
  | n + 1, h => by
      unfold countBelow
      rw [countBelow_disjoint_add p q hdisj n (Nat.le_of_succ_le h)]
      cases hp : p ⟨n, h⟩
      · cases q ⟨n, h⟩ <;> simp <;> omega
      · have hq := hdisj ⟨n, h⟩ hp
        simp [hq]
        omega

theorem liveCount_disjoint_add {K : Nat} (p q : Fin K → Bool)
    (hdisj : ∀ i, p i = true → q i = false) :
    liveCount (fun i => p i || q i) = liveCount p + liveCount q :=
  countBelow_disjoint_add p q hdisj K (Nat.le_refl K)

theorem countBelow_set_true {K : Nat} (v : Fin K → Bool) (slot : Fin K) (hv : v slot = false) :
    ∀ (n : Nat) (h : n ≤ K),
      countBelow (fun i => if i = slot then true else v i) n h =
        countBelow v n h + (if slot.val < n then 1 else 0)
  | 0, _ => by simp [countBelow]
  | n + 1, h => by
      unfold countBelow
      rw [countBelow_set_true v slot hv n (Nat.le_of_succ_le h)]
      by_cases heq : (⟨n, h⟩ : Fin K) = slot
      · have hval : slot.val = n := congrArg Fin.val heq.symm
        have hlt1 : ¬(slot.val < n) := by omega
        have hlt2 : slot.val < n + 1 := by omega
        simp [heq, hv, hlt1, hlt2]
      · have hne : slot.val ≠ n := by
          intro hval
          apply heq
          exact Fin.ext hval.symm
        by_cases hlt : slot.val < n
        · have hlt2 : slot.val < n + 1 := by omega
          simp [heq, hlt, hlt2]
          omega
        · have hlt2 : ¬(slot.val < n + 1) := by omega
          simp [heq, hlt, hlt2]

theorem liveCount_set_true {K : Nat} (v : Fin K → Bool) (slot : Fin K) (hv : v slot = false) :
    liveCount (fun i => if i = slot then true else v i) = liveCount v + 1 := by
  unfold liveCount
  rw [countBelow_set_true v slot hv K (Nat.le_refl K)]
  simp [slot.isLt]

theorem countBelow_set_false {K : Nat} (v : Fin K → Bool) (slot : Fin K) (hv : v slot = true) :
    ∀ (n : Nat) (h : n ≤ K),
      countBelow (fun i => if i = slot then false else v i) n h + (if slot.val < n then 1 else 0) =
        countBelow v n h
  | 0, _ => by simp [countBelow]
  | n + 1, h => by
      unfold countBelow
      have ih := countBelow_set_false v slot hv n (Nat.le_of_succ_le h)
      by_cases heq : (⟨n, h⟩ : Fin K) = slot
      · have hval : slot.val = n := congrArg Fin.val heq.symm
        have hlt1 : ¬(slot.val < n) := by omega
        have hlt2 : slot.val < n + 1 := by omega
        simp [heq, hv, hlt1, hlt2] at ih ⊢
        omega
      · have hne : slot.val ≠ n := by
          intro hval
          apply heq
          exact Fin.ext hval.symm
        by_cases hlt : slot.val < n
        · have hlt2 : slot.val < n + 1 := by omega
          simp only [heq, if_false, hlt, if_true, hlt2] at ih ⊢
          omega
        · have hlt2 : ¬(slot.val < n + 1) := by omega
          simp only [heq, if_false, hlt, hlt2] at ih ⊢
          omega

theorem liveCount_set_false {K : Nat} (v : Fin K → Bool) (slot : Fin K) (hv : v slot = true) :
    liveCount (fun i => if i = slot then false else v i) + 1 = liveCount v := by
  unfold liveCount
  have h := countBelow_set_false v slot hv K (Nat.le_refl K)
  simpa [slot.isLt] using h

/-- Invariant I2: live entries' `ahead` counts are an order-preserving bijection onto `0 .. n - 1`. -/
structure Inv {K : Nat} (s : State K) : Prop where
  bound : ∀ i, s.valid i = true → s.ahead i < liveCount s.valid
  order : ∀ i j, s.valid i = true → s.valid j = true →
            (s.ahead i < s.ahead j ↔ s.seq i < s.seq j)
  injSeq : ∀ i j, s.valid i = true → s.valid j = true → s.seq i = s.seq j → i = j
  fresh : ∀ i, s.valid i = true → s.seq i < s.next
  exact : ∀ a, a < liveCount s.valid → ∃ i, s.valid i = true ∧ s.ahead i = a

/-- Distinct live slots hold distinct `ahead` counts. -/
theorem ahead_inj {K : Nat} {s : State K} (h : Inv s) {i j : Fin K}
    (hi : s.valid i = true) (hj : s.valid j = true) (ha : s.ahead i = s.ahead j) : i = j := by
  have h1 : ¬(s.seq i < s.seq j) := by
    intro hlt
    have := (h.order i j hi hj).mpr hlt
    omega
  have h2 : ¬(s.seq j < s.seq i) := by
    intro hlt
    have := (h.order j i hj hi).mpr hlt
    omega
  exact h.injSeq i j hi hj (by omega)

/-- At most one live slot holds `ahead = 0` (response match uniqueness). -/
theorem ahead_zero_unique {K : Nat} {s : State K} (h : Inv s) {i j : Fin K}
    (hi : s.valid i = true) (hj : s.valid j = true)
    (hzi : s.ahead i = 0) (hzj : s.ahead j = 0) : i = j :=
  ahead_inj h hi hj (by omega)

/-- The live slot with `ahead = 0` is strictly the earliest live arrival. -/
theorem ahead_zero_oldest {K : Nat} {s : State K} (h : Inv s) {i j : Fin K}
    (hi : s.valid i = true) (hzi : s.ahead i = 0)
    (hj : s.valid j = true) (hne : j ≠ i) : s.seq i < s.seq j := by
  have hne0 : s.ahead j ≠ 0 := by
    intro hzj
    exact hne (ahead_zero_unique h hj hi hzj hzi)
  exact (h.order i j hi hj).mp (by omega)

/-- Whenever at least one entry is live, a live entry with `ahead = 0` exists. -/
theorem exists_ahead_zero {K : Nat} {s : State K} (h : Inv s) (hpos : 0 < liveCount s.valid) :
    ∃ i, s.valid i = true ∧ s.ahead i = 0 :=
  h.exact 0 hpos

/-- Native-offset matching uniqueness: if the `n` rows whose native tails are buffered in `H[0..1]`
occupy the oldest ranks `0 .. n - 1`, then at most one live unbuffered row holds `ahead = n`,
and that row is strictly older than every other live unbuffered row. -/
theorem native_offset_unique {K : Nat} {s : State K} (h : Inv s) (n : Nat)
    (buffered : Fin K → Bool)
    (hbuf : ∀ i, s.valid i = true → (buffered i = true ↔ s.ahead i < n)) :
    (∀ i j, s.valid i = true → buffered i = false → s.valid j = true → buffered j = false →
      s.ahead i = n → s.ahead j = n → i = j) ∧
    (∀ i j, s.valid i = true → buffered i = false → s.ahead i = n →
      s.valid j = true → buffered j = false → j ≠ i → s.seq i < s.seq j) := by
  constructor
  · intro i j hi _ hj _ hai haj
    exact ahead_inj h hi hj (hai.trans haj.symm)
  · intro i j hi _ hai hj hbj hne
    have hge : ¬(s.ahead j < n) := by
      intro hlt
      have hb := (hbuf j hj).mpr hlt
      rw [hbj] at hb
      cases hb
    have hneN : s.ahead j ≠ n := by
      intro heq
      exact hne (ahead_inj h hj hi (heq.trans hai.symm))
    exact (h.order i j hi hj).mp (by omega)

/-- Initial empty state. -/
def empty (K : Nat) : State K where
  valid := fun _ => false
  ahead := fun _ => 0
  seq := fun _ => 0
  next := 0

theorem empty_inv (K : Nat) : Inv (empty K) where
  bound := by intro i hi; simp [empty] at hi
  order := by intro i _ hi _; simp [empty] at hi
  injSeq := by intro i _ hi _; simp [empty] at hi
  fresh := by intro i hi; simp [empty] at hi
  exact := by
    intro a ha
    have h0 : liveCount (empty K).valid = 0 := countBelow_false K (Nat.le_refl K)
    omega

/-- Allocate a free slot: its `ahead` is the popcount of currently live entries of this ID. -/
def alloc {K : Nat} (s : State K) (slot : Fin K) : State K where
  valid := fun i => if i = slot then true else s.valid i
  ahead := fun i => if i = slot then liveCount s.valid else s.ahead i
  seq := fun i => if i = slot then s.next else s.seq i
  next := s.next + 1

theorem alloc_inv {K : Nat} {s : State K} (h : Inv s) (slot : Fin K) (hfree : s.valid slot = false) :
    Inv (alloc s slot) := by
  have hcnt : liveCount (alloc s slot).valid = liveCount s.valid + 1 :=
    liveCount_set_true s.valid slot hfree
  refine ⟨?_, ?_, ?_, ?_, ?_⟩
  · intro i hi
    rw [hcnt]
    by_cases his : i = slot
    · simp [alloc, his]
    · simp only [alloc, his, if_false] at hi ⊢
      have := h.bound i hi
      omega
  · intro i j hi hj
    by_cases his : i = slot <;> by_cases hjs : j = slot
    · simp [alloc, his, hjs]
    · simp only [alloc, his, hjs, if_true, if_false] at hi hj ⊢
      have hb := h.bound j hj
      have hf := h.fresh j hj
      constructor <;> intro _ <;> omega
    · simp only [alloc, his, hjs, if_true, if_false] at hi hj ⊢
      have hb := h.bound i hi
      have hf := h.fresh i hi
      constructor <;> intro _ <;> omega
    · simp only [alloc, his, hjs, if_false] at hi hj ⊢
      exact h.order i j hi hj
  · intro i j hi hj hseq
    by_cases his : i = slot <;> by_cases hjs : j = slot
    · exact his.trans hjs.symm
    · simp only [alloc, his, hjs, if_true, if_false] at hi hj hseq
      have hf := h.fresh j hj
      omega
    · simp only [alloc, his, hjs, if_true, if_false] at hi hj hseq
      have hf := h.fresh i hi
      omega
    · simp only [alloc, his, hjs, if_false] at hi hj hseq
      exact h.injSeq i j hi hj hseq
  · intro i hi
    by_cases his : i = slot
    · simp [alloc, his]
    · simp only [alloc, his, if_false] at hi ⊢
      have hf := h.fresh i hi
      omega
  · intro a ha
    rw [hcnt] at ha
    by_cases htop : a = liveCount s.valid
    · exact ⟨slot, by simp [alloc], by simp [alloc, htop]⟩
    · obtain ⟨i, hvi, hai⟩ := h.exact a (by omega)
      have hne : i ≠ slot := by
        intro heq
        rw [heq] at hvi
        simp [hfree] at hvi
      exact ⟨i, by simp [alloc, hne, hvi], by simp [alloc, hne, hai]⟩

/-- Release the live entry with `ahead = 0` and decrement `ahead` on surviving live entries. -/
def release {K : Nat} (s : State K) (slot : Fin K) : State K where
  valid := fun i => if i = slot then false else s.valid i
  ahead := fun i => if i = slot then 0 else s.ahead i - 1
  seq := s.seq
  next := s.next

theorem release_inv {K : Nat} {s : State K} (h : Inv s) (slot : Fin K)
    (hlive : s.valid slot = true) (hzero : s.ahead slot = 0) : Inv (release s slot) := by
  have hcnt : liveCount (release s slot).valid + 1 = liveCount s.valid :=
    liveCount_set_false s.valid slot hlive
  have hpos : ∀ i, i ≠ slot → s.valid i = true → 0 < s.ahead i := by
    intro i hne hvi
    have hne0 : s.ahead i ≠ 0 := by
      intro hz
      exact hne (ahead_zero_unique h hvi hlive hz hzero)
    omega
  refine ⟨?_, ?_, ?_, ?_, ?_⟩
  · intro i hi
    by_cases his : i = slot
    · simp [release, his] at hi
    · simp only [release, his, if_false] at hi ⊢
      have hb := h.bound i hi
      have hp := hpos i his hi
      dsimp only [release] at hcnt
      omega
  · intro i j hi hj
    by_cases his : i = slot
    · simp [release, his] at hi
    · by_cases hjs : j = slot
      · simp [release, hjs] at hj
      · simp only [release, his, hjs, if_false] at hi hj ⊢
        have hpi := hpos i his hi
        have hpj := hpos j hjs hj
        have hord := h.order i j hi hj
        constructor
        · intro hlt
          exact hord.mp (by omega)
        · intro hlt
          have := hord.mpr hlt
          omega
  · intro i j hi hj hseq
    by_cases his : i = slot
    · simp [release, his] at hi
    · by_cases hjs : j = slot
      · simp [release, hjs] at hj
      · simp only [release, his, hjs, if_false] at hi hj hseq
        exact h.injSeq i j hi hj hseq
  · intro i hi
    by_cases his : i = slot
    · simp [release, his] at hi
    · simp only [release, his, if_false] at hi ⊢
      exact h.fresh i hi
  · intro a ha
    obtain ⟨i, hvi, hai⟩ := h.exact (a + 1) (by omega)
    have hne : i ≠ slot := by
      intro heq
      rw [heq] at hai
      omega
    exact ⟨i, by simp [release, hne, hvi], by simp [release, hne, hai]⟩

/-- Simultaneous release of `relSlot` (`ahead = 0`) and allocation of `allocSlot` (either `relSlot`
itself or a free slot). -/
def releaseAlloc {K : Nat} (s : State K) (relSlot allocSlot : Fin K) : State K :=
  alloc (release s relSlot) allocSlot

theorem releaseAlloc_inv {K : Nat} {s : State K} (h : Inv s) (relSlot allocSlot : Fin K)
    (hlive : s.valid relSlot = true) (hzero : s.ahead relSlot = 0)
    (hfree : allocSlot = relSlot ∨ s.valid allocSlot = false) :
    Inv (releaseAlloc s relSlot allocSlot) := by
  have hr : Inv (release s relSlot) := release_inv h relSlot hlive hzero
  have haf : (release s relSlot).valid allocSlot = false := by
    cases hfree with
    | inl heq => simp [release, heq]
    | inr hf =>
      by_cases heq : allocSlot = relSlot
      · simp [release, heq]
      · simp [release, heq, hf]
  exact alloc_inv hr allocSlot haf

/-- Legal single-cycle actions for one target ID. -/
inductive Action (K : Nat) where
  | idle
  | alloc (slot : Fin K)
  | release (slot : Fin K)
  | releaseAlloc (relSlot allocSlot : Fin K)

/-- Legal step relation emitting an optional completed sequence number. -/
inductive Step {K : Nat} : State K → Action K → State K → Option Nat → Prop where
  | idle (s : State K) : Step s .idle s none
  | alloc (s : State K) (slot : Fin K) (hfree : s.valid slot = false) :
      Step s (.alloc slot) (alloc s slot) none
  | release (s : State K) (slot : Fin K)
      (hlive : s.valid slot = true) (hzero : s.ahead slot = 0) :
      Step s (.release slot) (release s slot) (some (s.seq slot))
  | releaseAlloc (s : State K) (relSlot allocSlot : Fin K)
      (hlive : s.valid relSlot = true) (hzero : s.ahead relSlot = 0)
      (hfree : allocSlot = relSlot ∨ s.valid allocSlot = false) :
      Step s (.releaseAlloc relSlot allocSlot) (releaseAlloc s relSlot allocSlot) (some (s.seq relSlot))

/-- Strict FIFO list order: every earlier element is strictly less than every later element. -/
def StrictlyIncreasing : List Nat → Prop
  | [] => True
  | x :: xs => (∀ y ∈ xs, x < y) ∧ StrictlyIncreasing xs

theorem strictlyIncreasing_append {xs : List Nat} {z : Nat}
    (hinc : StrictlyIncreasing xs) (hgt : ∀ y ∈ xs, y < z) :
    StrictlyIncreasing (xs ++ [z]) := by
  induction xs with
  | nil =>
      simp [StrictlyIncreasing]
  | cons a rest ih =>
      obtain ⟨hlt, hrest⟩ := hinc
      refine ⟨?_, ih hrest (fun y hy => hgt y (List.mem_cons_of_mem a hy))⟩
      intro y hy
      have hy' : y ∈ rest ++ [z] := hy
      rw [List.mem_append] at hy'
      cases hy' with
      | inl hmem => exact hlt y hmem
      | inr hmem =>
          simp only [List.mem_singleton] at hmem
          rw [hmem]
          exact hgt a (List.mem_cons_self)

/-- Combined trace invariant tying `Inv` to the sequence of completed responses. -/
structure TraceInv {K : Nat} (s : State K) (out : List Nat) : Prop where
  inv : Inv s
  fifo : StrictlyIncreasing out
  older : ∀ r ∈ out, ∀ i, s.valid i = true → r < s.seq i
  belowNext : ∀ r ∈ out, r < s.next

def appendOpt (out : List Nat) : Option Nat → List Nat
  | none => out
  | some r => out ++ [r]

theorem traceInv_step {K : Nat} {s s' : State K} {act : Action K} {emitted : Option Nat}
    {out : List Nat} (ht : TraceInv s out) (hstep : Step s act s' emitted) :
    TraceInv s' (appendOpt out emitted) := by
  cases hstep with
  | idle =>
      exact ht
  | alloc slot hfree =>
      refine ⟨alloc_inv ht.inv slot hfree, ht.fifo, ?_, ?_⟩
      · intro r hr i hi
        by_cases his : i = slot
        · simp only [alloc, his, if_true]
          exact ht.belowNext r hr
        · simp only [alloc, his, if_false] at hi ⊢
          exact ht.older r hr i hi
      · intro r hr
        have := ht.belowNext r hr
        simp only [alloc]
        omega
  | release slot hlive hzero =>
      refine ⟨release_inv ht.inv slot hlive hzero, ?_, ?_, ?_⟩
      · exact strictlyIncreasing_append ht.fifo (fun r hr => ht.older r hr slot hlive)
      · intro r hr i hi
        by_cases his : i = slot
        · simp [release, his] at hi
        · simp only [release, his, if_false] at hi ⊢
          simp only [appendOpt, List.mem_append, List.mem_singleton] at hr
          cases hr with
          | inl hmem => exact ht.older r hmem i hi
          | inr hmem =>
              rw [hmem]
              exact ahead_zero_oldest ht.inv hlive hzero hi his
      · intro r hr
        simp only [appendOpt, List.mem_append, List.mem_singleton] at hr
        cases hr with
        | inl hmem => exact ht.belowNext r hmem
        | inr hmem =>
            rw [hmem]
            exact ht.inv.fresh slot hlive
  | releaseAlloc relSlot allocSlot hlive hzero hfree =>
      have hr : TraceInv (release s relSlot) (out ++ [s.seq relSlot]) := by
        refine ⟨release_inv ht.inv relSlot hlive hzero, ?_, ?_, ?_⟩
        · exact strictlyIncreasing_append ht.fifo (fun r hr => ht.older r hr relSlot hlive)
        · intro r hr i hi
          by_cases his : i = relSlot
          · simp [release, his] at hi
          · simp only [release, his, if_false] at hi ⊢
            rw [List.mem_append] at hr
            cases hr with
            | inl hmem => exact ht.older r hmem i hi
            | inr hmem =>
                simp only [List.mem_singleton] at hmem
                rw [hmem]
                exact ahead_zero_oldest ht.inv hlive hzero hi his
        · intro r hr
          rw [List.mem_append] at hr
          cases hr with
          | inl hmem => exact ht.belowNext r hmem
          | inr hmem =>
              simp only [List.mem_singleton] at hmem
              rw [hmem]
              exact ht.inv.fresh relSlot hlive
      have haf : (release s relSlot).valid allocSlot = false := by
        cases hfree with
        | inl heq => simp [release, heq]
        | inr hf =>
            by_cases heq : allocSlot = relSlot
            · simp [release, heq]
            · simp [release, heq, hf]
      have ha : TraceInv (alloc (release s relSlot) allocSlot) (out ++ [s.seq relSlot]) := by
        refine ⟨alloc_inv hr.inv allocSlot haf, hr.fifo, ?_, ?_⟩
        · intro r hmem i hi
          by_cases his : i = allocSlot
          · simp only [alloc, his, if_true]
            exact hr.belowNext r hmem
          · simp only [alloc, his, if_false] at hi ⊢
            exact hr.older r hmem i hi
        · intro r hmem
          have := hr.belowNext r hmem
          simp only [alloc]
          omega
      exact ha

/-- Multi-step execution collecting all released arrival sequence numbers. -/
inductive Trace {K : Nat} : State K → List Nat → Prop where
  | init : Trace (empty K) []
  | step {s s' : State K} {out : List Nat} {act : Action K} {emitted : Option Nat} :
      Trace s out → Step s act s' emitted → Trace s' (appendOpt out emitted)

/-- Main theorem: for any target capacity `K`, every reachable state satisfies I2 and every
completed response of the ID leaves in strictly increasing allocation order. -/
theorem same_id_fifo {K : Nat} {s : State K} {out : List Nat} (ht : Trace s out) :
    Inv s ∧ StrictlyIncreasing out := by
  suffices h : TraceInv s out from ⟨h.inv, h.fifo⟩
  induction ht with
  | init =>
      refine ⟨empty_inv K, by simp [StrictlyIncreasing], ?_, ?_⟩
      · intro r hr; simp at hr
      · intro r hr; simp at hr
  | step _ hstep ih =>
      exact traceInv_step ih hstep

/-!
## Fixed-width `BitVec w` model-layer refinement and non-overflow / non-underflow
-/

theorem bv_ofNat_toNat_of_lt {w n : Nat} (h : n < 2 ^ w) :
    (BitVec.ofNat w n).toNat = n := by
  rw [BitVec.toNat_ofNat]
  exact Nat.mod_eq_of_lt h

theorem bv_sub_one_toNat {w : Nat} (x : BitVec w) (hpos : 0 < x.toNat) :
    (x - BitVec.ofNat w 1).toNat = x.toNat - 1 := by
  have hlt : x.toNat < 2 ^ w := x.isLt
  have h1lt : 1 < 2 ^ w := by omega
  rw [BitVec.toNat_sub, bv_ofNat_toNat_of_lt h1lt]
  have hrew : 2 ^ w - 1 + x.toNat = (x.toNat - 1) + 2 ^ w := by omega
  rw [hrew, Nat.add_mod_right, Nat.mod_eq_of_lt (by omega)]

theorem liveCount_lt_of_free {K : Nat} (v : Fin K → Bool) (slot : Fin K) (hfree : v slot = false) :
    liveCount v < K := by
  have hinc := liveCount_set_true v slot hfree
  have hle := liveCount_le_cap (fun i => if i = slot then true else v i)
  omega

/-- Fixed-width `w`-bit per-ID slot state across `K` slots. -/
structure BVState (K w : Nat) where
  valid : Fin K → Bool
  ahead : Fin K → BitVec w
  seq : Fin K → Nat
  next : Nat

/-- Project a fixed-width `BitVec w` state to the abstract `Nat` state. -/
def bvToNat {K w : Nat} (s : BVState K w) : State K where
  valid := s.valid
  ahead := fun i => (s.ahead i).toNat
  seq := s.seq
  next := s.next

/-- Initial empty fixed-width state. -/
def bvEmpty (K w : Nat) : BVState K w where
  valid := fun _ => false
  ahead := fun _ => BitVec.ofNat w 0
  seq := fun _ => 0
  next := 0

theorem bvToNat_empty (K w : Nat) : bvToNat (bvEmpty K w) = empty K := by
  unfold bvToNat bvEmpty empty
  simp

/-- Allocate a free slot using `w`-bit unsigned popcount initialization. -/
def bvAlloc {K w : Nat} (s : BVState K w) (slot : Fin K) : BVState K w where
  valid := fun i => if i = slot then true else s.valid i
  ahead := fun i => if i = slot then BitVec.ofNat w (liveCount s.valid) else s.ahead i
  seq := fun i => if i = slot then s.next else s.seq i
  next := s.next + 1

/-- Under `K ≤ 2 ^ w`, allocating into a free slot never overflows `w`-bit `ahead` and matches `alloc`. -/
theorem bvAlloc_no_overflow {K w : Nat} (hcap : K ≤ 2 ^ w) (s : BVState K w) (slot : Fin K)
    (hfree : s.valid slot = false) :
    liveCount s.valid < 2 ^ w ∧ bvToNat (bvAlloc s slot) = alloc (bvToNat s) slot := by
  have hltK : liveCount s.valid < K := liveCount_lt_of_free s.valid slot hfree
  have hltW : liveCount s.valid < 2 ^ w := by omega
  refine ⟨hltW, ?_⟩
  unfold bvToNat bvAlloc alloc
  congr 1
  funext i
  by_cases his : i = slot
  · simp [his, bv_ofNat_toNat_of_lt hltW]
  · simp [his]

/-- Release the `ahead = 0` entry and decrement `ahead` by `1#w` on surviving live entries. -/
def bvRelease {K w : Nat} (s : BVState K w) (slot : Fin K) : BVState K w where
  valid := fun i => if i = slot then false else s.valid i
  ahead := fun i =>
    if i = slot then BitVec.ofNat w 0
    else if s.valid i then s.ahead i - BitVec.ofNat w 1
    else BitVec.ofNat w 0
  seq := s.seq
  next := s.next

/-- Release never underflows `s.ahead i - 1#w` on any surviving live entry and preserves `Inv`. -/
theorem bvRelease_no_underflow {K w : Nat} {s : BVState K w} (h : Inv (bvToNat s)) (slot : Fin K)
    (hlive : s.valid slot = true) (hzero : (s.ahead slot).toNat = 0) :
    (∀ i, i ≠ slot → s.valid i = true →
      0 < (s.ahead i).toNat ∧ (s.ahead i - BitVec.ofNat w 1).toNat = (s.ahead i).toNat - 1) ∧
    (∀ i, (bvRelease s slot).valid i = true →
      ((bvRelease s slot).ahead i).toNat = (release (bvToNat s) slot).ahead i) := by
  have hpos : ∀ i, i ≠ slot → s.valid i = true → 0 < (s.ahead i).toNat := by
    intro i hne hvi
    have hne0 : (bvToNat s).ahead i ≠ 0 := by
      intro hz
      exact hne (ahead_zero_unique h hvi hlive hz hzero)
    exact Nat.pos_of_ne_zero hne0
  constructor
  · intro i hne hvi
    have hp := hpos i hne hvi
    exact ⟨hp, bv_sub_one_toNat (s.ahead i) hp⟩
  · intro i hi
    by_cases his : i = slot
    · simp [bvRelease, his] at hi
    · simp only [bvRelease, his, if_false] at hi ⊢
      have hp := hpos i his hi
      simp [hi, release, bvToNat, his, bv_sub_one_toNat (s.ahead i) hp]

/-- Simultaneous fixed-width release and allocation (including same-slot reuse). -/
def bvReleaseAlloc {K w : Nat} (s : BVState K w) (relSlot allocSlot : Fin K) : BVState K w :=
  bvAlloc (bvRelease s relSlot) allocSlot

/-- Equivalence of two `State K` values on all live entries, valid mask and `next`. -/
def LiveEq {K : Nat} (a b : State K) : Prop :=
  a.valid = b.valid ∧ a.next = b.next ∧
  (∀ i, a.valid i = true → a.ahead i = b.ahead i ∧ a.seq i = b.seq i)

theorem traceInv_of_liveEq {K : Nat} {a b : State K} {out : List Nat}
    (heq : LiveEq a b) (ht : TraceInv a out) : TraceInv b out := by
  obtain ⟨hv, hnext, hlive⟩ := heq
  have hval : ∀ i, b.valid i = true → a.valid i = true := by
    intro i hi; rw [hv]; exact hi
  have hcnt : liveCount b.valid = liveCount a.valid := by rw [hv]
  refine ⟨⟨?_, ?_, ?_, ?_, ?_⟩, ht.fifo, ?_, ?_⟩
  · intro i hi
    have ha := hval i hi
    rw [hcnt, ← (hlive i ha).1]
    exact ht.inv.bound i ha
  · intro i j hi hj
    have hai := hval i hi
    have haj := hval j hj
    rw [← (hlive i hai).1, ← (hlive j haj).1, ← (hlive i hai).2, ← (hlive j haj).2]
    exact ht.inv.order i j hai haj
  · intro i j hi hj hseq
    have hai := hval i hi
    have haj := hval j hj
    rw [← (hlive i hai).2, ← (hlive j haj).2] at hseq
    exact ht.inv.injSeq i j hai haj hseq
  · intro i hi
    have ha := hval i hi
    rw [← hnext, ← (hlive i ha).2]
    exact ht.inv.fresh i ha
  · intro x hx
    rw [hcnt] at hx
    obtain ⟨i, hvi, hai⟩ := ht.inv.exact x hx
    refine ⟨i, ?_, ?_⟩
    · rw [← hv]; exact hvi
    · rw [← (hlive i hvi).1]; exact hai
  · intro r hr i hi
    have ha := hval i hi
    rw [← (hlive i ha).2]
    exact ht.older r hr i ha
  · intro r hr
    rw [← hnext]
    exact ht.belowNext r hr

theorem bvRelease_liveEq {K w : Nat} {s : BVState K w} (h : Inv (bvToNat s)) (slot : Fin K)
    (hlive : s.valid slot = true) (hzero : (s.ahead slot).toNat = 0) :
    LiveEq (release (bvToNat s) slot) (bvToNat (bvRelease s slot)) := by
  have ⟨_, heq⟩ := bvRelease_no_underflow h slot hlive hzero
  refine ⟨rfl, rfl, ?_⟩
  intro i hi
  exact ⟨(heq i hi).symm, rfl⟩

theorem bvReleaseAlloc_no_wrap {K w : Nat} (hcap : K ≤ 2 ^ w) {s : BVState K w}
    (h : Inv (bvToNat s)) (relSlot allocSlot : Fin K)
    (hlive : s.valid relSlot = true) (hzero : (s.ahead relSlot).toNat = 0)
    (hfree : allocSlot = relSlot ∨ s.valid allocSlot = false) :
    liveCount (bvRelease s relSlot).valid < 2 ^ w ∧
    LiveEq (releaseAlloc (bvToNat s) relSlot allocSlot)
           (bvToNat (bvReleaseAlloc s relSlot allocSlot)) := by
  have haf : (bvRelease s relSlot).valid allocSlot = false := by
    cases hfree with
    | inl heq => simp [bvRelease, heq]
    | inr hf =>
      by_cases heq : allocSlot = relSlot
      · simp [bvRelease, heq]
      · simp [bvRelease, heq, hf]
  have ⟨hltW, halloc⟩ := bvAlloc_no_overflow hcap (bvRelease s relSlot) allocSlot haf
  have ⟨_, hrelEq⟩ := bvRelease_no_underflow h relSlot hlive hzero
  refine ⟨hltW, ?_⟩
  rw [bvReleaseAlloc, halloc]
  refine ⟨rfl, rfl, ?_⟩
  intro i hi
  by_cases his : i = allocSlot
  · simp [releaseAlloc, alloc, release, bvToNat, bvRelease, his]
  · simp only [releaseAlloc, alloc, his, if_false] at hi ⊢
    have hi' : (bvRelease s relSlot).valid i = true := hi
    exact ⟨(hrelEq i hi').symm, rfl⟩

/-- Legal single-cycle `BitVec w` step relation. -/
inductive BVStep {K w : Nat} : BVState K w → Action K → BVState K w → Option Nat → Prop where
  | idle (s : BVState K w) : BVStep s .idle s none
  | alloc (s : BVState K w) (slot : Fin K) (hfree : s.valid slot = false) :
      BVStep s (.alloc slot) (bvAlloc s slot) none
  | release (s : BVState K w) (slot : Fin K)
      (hlive : s.valid slot = true) (hzero : (s.ahead slot).toNat = 0) :
      BVStep s (.release slot) (bvRelease s slot) (some (s.seq slot))
  | releaseAlloc (s : BVState K w) (relSlot allocSlot : Fin K)
      (hlive : s.valid relSlot = true) (hzero : (s.ahead relSlot).toNat = 0)
      (hfree : allocSlot = relSlot ∨ s.valid allocSlot = false) :
      BVStep s (.releaseAlloc relSlot allocSlot) (bvReleaseAlloc s relSlot allocSlot)
        (some (s.seq relSlot))

/-- Multi-step execution of fixed-width `BitVec w` states. -/
inductive BVTrace {K w : Nat} : BVState K w → List Nat → Prop where
  | init : BVTrace (bvEmpty K w) []
  | step {s s' : BVState K w} {out : List Nat} {act : Action K} {emitted : Option Nat} :
      BVTrace s out → BVStep s act s' emitted → BVTrace s' (appendOpt out emitted)

theorem bvTraceInv_step {K w : Nat} (hcap : K ≤ 2 ^ w) {s s' : BVState K w} {act : Action K}
    {emitted : Option Nat} {out : List Nat} (ht : TraceInv (bvToNat s) out)
    (hstep : BVStep s act s' emitted) :
    TraceInv (bvToNat s') (appendOpt out emitted) := by
  cases hstep with
  | idle =>
      exact ht
  | alloc slot hfree =>
      have ⟨_, heq⟩ := bvAlloc_no_overflow hcap s slot hfree
      rw [heq]
      exact traceInv_step ht (Step.alloc (bvToNat s) slot hfree)
  | release slot hlive hzero =>
      have hst := traceInv_step ht (Step.release (bvToNat s) slot hlive hzero)
      exact traceInv_of_liveEq (bvRelease_liveEq ht.inv slot hlive hzero) hst
  | releaseAlloc relSlot allocSlot hlive hzero hfree =>
      have hst := traceInv_step ht (Step.releaseAlloc (bvToNat s) relSlot allocSlot hlive hzero hfree)
      have ⟨_, hle⟩ := bvReleaseAlloc_no_wrap hcap ht.inv relSlot allocSlot hlive hzero hfree
      exact traceInv_of_liveEq hle hst

/-- Fixed-width main theorem: whenever `K ≤ 2 ^ w`, every reachable `BitVec w` state preserves
invariant I2 without overflow or underflow, bounds every live `ahead` below `K`, and delivers
same-ID responses in strict FIFO order. -/
theorem bv_same_id_fifo {K w : Nat} (hcap : K ≤ 2 ^ w) {s : BVState K w} {out : List Nat}
    (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧
    (∀ i, s.valid i = true → (s.ahead i).toNat < K) := by
  have htr : TraceInv (bvToNat s) out := by
    induction ht with
    | init =>
        rw [bvToNat_empty]
        refine ⟨empty_inv K, by simp [StrictlyIncreasing], ?_, ?_⟩
        · intro r hr; simp at hr
        · intro r hr; simp at hr
    | step _ hstep ih =>
        exact bvTraceInv_step hcap ih hstep
  refine ⟨htr.inv, htr.fifo, ?_⟩
  intro i hi
  have hb := htr.inv.bound i hi
  have hle := liveCount_le_cap s.valid
  exact Nat.lt_of_lt_of_le hb hle

theorem width_ok_2 : 2 ≤ 2 ^ 1 := by decide
theorem width_ok_12 : 12 ≤ 2 ^ 4 := by decide
theorem width_ok_16 : 16 ≤ 2 ^ 4 := by decide
theorem width_ok_32 : 32 ≤ 2 ^ 5 := by decide
theorem width_ok_64 : 64 ≤ 2 ^ 6 := by decide
theorem width_ok_128 : 128 ≤ 2 ^ 7 := by decide

theorem bv_same_id_fifo_2 {s : BVState 2 1} {out : List Nat} (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧ (∀ i, s.valid i = true → (s.ahead i).toNat < 2) :=
  bv_same_id_fifo width_ok_2 ht

theorem bv_same_id_fifo_12 {s : BVState 12 4} {out : List Nat} (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧ (∀ i, s.valid i = true → (s.ahead i).toNat < 12) :=
  bv_same_id_fifo width_ok_12 ht

theorem bv_same_id_fifo_16 {s : BVState 16 4} {out : List Nat} (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧ (∀ i, s.valid i = true → (s.ahead i).toNat < 16) :=
  bv_same_id_fifo width_ok_16 ht

theorem bv_same_id_fifo_32 {s : BVState 32 5} {out : List Nat} (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧ (∀ i, s.valid i = true → (s.ahead i).toNat < 32) :=
  bv_same_id_fifo width_ok_32 ht

theorem bv_same_id_fifo_64 {s : BVState 64 6} {out : List Nat} (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧ (∀ i, s.valid i = true → (s.ahead i).toNat < 64) :=
  bv_same_id_fifo width_ok_64 ht

theorem bv_same_id_fifo_128 {s : BVState 128 7} {out : List Nat} (ht : BVTrace s out) :
    Inv (bvToNat s) ∧ StrictlyIncreasing out ∧ (∀ i, s.valid i = true → (s.ahead i).toNat < 128) :=
  bv_same_id_fifo width_ok_128 ht

/-!
## Compact row-table lifecycle, dual-direction shared pool, keyed counters, and non-interleaving rank

Separates row ownership (`owned`: non-FREE), ordering liveness (`live`: owned ∧ ¬orderDone),
native tail buffering (`nativeDone`: native tail captured into `H[0..1]` while still `live`),
and delayed 1-cycle credit release (`orderDone`: awaiting `FREE`).
-/

/-- Lifecycle phases of a compact target row. -/
inductive RowPhase where
  | free
  | active
  | nativeDone
  | orderDone
  deriving DecidableEq

/-- Direction of an owned row in a shared pool. -/
inductive Dir where
  | read
  | write
  deriving DecidableEq

/-- Shared-pool compact row table over `K` physical rows and key type `Key`. -/
structure PoolTable (K : Nat) (Key : Type) [DecidableEq Key] where
  phase : Fin K → RowPhase
  dir : Fin K → Dir
  key : Fin K → Key
  ahead : Fin K → Nat
  seq : Fin K → Nat
  nextSeq : Dir → Key → Nat
  keyCnt : Dir → Key → Nat

def PoolTable.owned {K : Nat} {Key : Type} [DecidableEq Key] (t : PoolTable K Key) (i : Fin K) : Bool :=
  decide (t.phase i ≠ .free)

def PoolTable.live {K : Nat} {Key : Type} [DecidableEq Key] (t : PoolTable K Key) (i : Fin K) : Bool :=
  decide (t.phase i = .active ∨ t.phase i = .nativeDone)

def PoolTable.delayed {K : Nat} {Key : Type} [DecidableEq Key] (t : PoolTable K Key) (i : Fin K) : Bool :=
  decide (t.phase i = .orderDone)

def PoolTable.dirKeyLive {K : Nat} {Key : Type} [DecidableEq Key]
    (t : PoolTable K Key) (d : Dir) (k : Key) (i : Fin K) : Bool :=
  t.live i && decide (t.dir i = d ∧ t.key i = k)

/-- Project one `(dir, key)` slice of the compact row table to a `State K`. -/
def PoolTable.slice {K : Nat} {Key : Type} [DecidableEq Key]
    (t : PoolTable K Key) (d : Dir) (k : Key) : State K where
  valid := t.dirKeyLive d k
  ahead := t.ahead
  seq := t.seq
  next := t.nextSeq d k

/-- Exact pool conservation: total owned rows equal live ordering rows plus delayed-release rows,
bounded by capacity `K`. -/
theorem pool_ownership_conservation {K : Nat} {Key : Type} [DecidableEq Key] (t : PoolTable K Key) :
    liveCount t.owned = liveCount t.live + liveCount t.delayed ∧ liveCount t.owned ≤ K := by
  have hdisj : ∀ i, t.live i = true → t.delayed i = false := by
    intro i hl
    simp [PoolTable.live, PoolTable.delayed] at hl ⊢
    rcases hl with h | h <;> simp [h]
  have heq : t.owned = fun i => t.live i || t.delayed i := by
    funext i
    cases hp : t.phase i <;> simp [PoolTable.owned, PoolTable.live, PoolTable.delayed, hp]
  refine ⟨?_, liveCount_le_cap t.owned⟩
  rw [heq]
  exact liveCount_disjoint_add t.live t.delayed hdisj

/-- Invariant of the dual-direction shared compact row table:
every `(dir, key)` slice satisfies `Inv`, and keyed admission `keyCnt` equals the exact live count. -/
structure PoolInv {K : Nat} {Key : Type} [DecidableEq Key] (t : PoolTable K Key) : Prop where
  sliceInv : ∀ d k, Inv (t.slice d k)
  cntExact : ∀ d k, t.keyCnt d k = liveCount (t.dirKeyLive d k)

/-- Simultaneous dual admission into two distinct free rows (one read of key `kr`, one write of
key `kw`) preserves `PoolInv` across all `(dir, key)` domains, updates keyed admission counters
exactness, and increases total owned rows by 2. -/
def PoolTable.dualAdmit {K : Nat} {Key : Type} [DecidableEq Key]
    (t : PoolTable K Key) (rSlot wSlot : Fin K) (kr kw : Key) : PoolTable K Key where
  phase := fun i => if i = rSlot then .active else if i = wSlot then .active else t.phase i
  dir := fun i => if i = rSlot then .read else if i = wSlot then .write else t.dir i
  key := fun i => if i = rSlot then kr else if i = wSlot then kw else t.key i
  ahead := fun i =>
    if i = rSlot then t.keyCnt .read kr
    else if i = wSlot then t.keyCnt .write kw
    else t.ahead i
  seq := fun i =>
    if i = rSlot then t.nextSeq .read kr
    else if i = wSlot then t.nextSeq .write kw
    else t.seq i
  nextSeq := fun d k =>
    if d = .read ∧ k = kr then t.nextSeq .read kr + 1
    else if d = .write ∧ k = kw then t.nextSeq .write kw + 1
    else t.nextSeq d k
  keyCnt := fun d k =>
    if d = .read ∧ k = kr then t.keyCnt .read kr + 1
    else if d = .write ∧ k = kw then t.keyCnt .write kw + 1
    else t.keyCnt d k

theorem inv_of_liveEq {K : Nat} {a b : State K} (heq : LiveEq a b) (h : Inv a) : Inv b := by
  obtain ⟨hv, hnext, hlive⟩ := heq
  have hval : ∀ i, b.valid i = true → a.valid i = true := by
    intro i hi; rw [hv]; exact hi
  have hcnt : liveCount b.valid = liveCount a.valid := by rw [hv]
  refine ⟨?_, ?_, ?_, ?_, ?_⟩
  · intro i hi
    have ha := hval i hi
    rw [hcnt, ← (hlive i ha).1]
    exact h.bound i ha
  · intro i j hi hj
    have hai := hval i hi
    have haj := hval j hj
    rw [← (hlive i hai).1, ← (hlive j haj).1, ← (hlive i hai).2, ← (hlive j haj).2]
    exact h.order i j hai haj
  · intro i j hi hj hseq
    have hai := hval i hi
    have haj := hval j hj
    rw [← (hlive i hai).2, ← (hlive j haj).2] at hseq
    exact h.injSeq i j hai haj hseq
  · intro i hi
    have ha := hval i hi
    rw [← hnext, ← (hlive i ha).2]
    exact h.fresh i ha
  · intro x hx
    rw [hcnt] at hx
    obtain ⟨i, hvi, hai⟩ := h.exact x hx
    refine ⟨i, ?_, ?_⟩
    · rw [← hv]; exact hvi
    · rw [← (hlive i hvi).1]; exact hai

/-- Empty compact row table. -/
def PoolTable.empty (K : Nat) (Key : Type) [DecidableEq Key] [Inhabited Key] : PoolTable K Key where
  phase := fun _ => .free
  dir := fun _ => .read
  key := fun _ => default
  ahead := fun _ => 0
  seq := fun _ => 0
  nextSeq := fun _ _ => 0
  keyCnt := fun _ _ => 0

theorem pool_empty_inv (K : Nat) (Key : Type) [DecidableEq Key] [Inhabited Key] :
    PoolInv (PoolTable.empty K Key) := by
  refine ⟨?_, ?_⟩
  · intro d k
    have hslice : (PoolTable.empty K Key).slice d k = empty K := by
      have hfalse : (PoolTable.empty K Key).dirKeyLive d k = fun _ => false := by
        funext i
        simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.empty]
      unfold PoolTable.slice
      rw [hfalse]
      rfl
    rw [hslice]
    exact empty_inv K
  · intro d k
    have hfalse : (PoolTable.empty K Key).dirKeyLive d k = fun _ => false := by
      funext i
      simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.empty]
    rw [hfalse]
    simp [PoolTable.empty, liveCount, countBelow_false]

/-- Simultaneous dual admission into two distinct free rows (one read of key `kr`, one write of
key `kw`) preserves `PoolInv` across all `(dir, key)` domains and increases total owned rows by 2. -/
theorem dualAdmit_preserves_inv {K : Nat} {Key : Type} [DecidableEq Key]
    {t : PoolTable K Key} (h : PoolInv t) {rSlot wSlot : Fin K} (hne : rSlot ≠ wSlot)
    (hrFree : t.phase rSlot = .free) (hwFree : t.phase wSlot = .free) (kr kw : Key) :
    PoolInv (t.dualAdmit rSlot wSlot kr kw) ∧
    liveCount (t.dualAdmit rSlot wSlot kr kw).owned = liveCount t.owned + 2 := by
  have hrNotLive : ∀ d k, t.dirKeyLive d k rSlot = false := by
    intro d k; simp [PoolTable.dirKeyLive, PoolTable.live, hrFree]
  have hwNotLive : ∀ d k, t.dirKeyLive d k wSlot = false := by
    intro d k; simp [PoolTable.dirKeyLive, PoolTable.live, hwFree]
  have hlive_r : (t.dualAdmit rSlot wSlot kr kw).dirKeyLive .read kr =
      fun i => if i = rSlot then true else t.dirKeyLive .read kr i := by
    funext i
    by_cases hir : i = rSlot
    · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hir]
    · by_cases hiw : i = wSlot
      · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hiw, hne.symm, hwFree]
      · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hir, hiw]
  have hlive_w : (t.dualAdmit rSlot wSlot kr kw).dirKeyLive .write kw =
      fun i => if i = wSlot then true else t.dirKeyLive .write kw i := by
    funext i
    by_cases hiw : i = wSlot
    · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hiw, hne.symm]
    · by_cases hir : i = rSlot
      · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hir, hne, hrFree]
      · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hir, hiw]
  have hlive_other : ∀ d k, ¬(d = .read ∧ k = kr) → ¬(d = .write ∧ k = kw) →
      (t.dualAdmit rSlot wSlot kr kw).dirKeyLive d k = t.dirKeyLive d k := by
    intro d k hnr hnw
    funext i
    by_cases hir : i = rSlot
    · have hne' : ¬(Dir.read = d ∧ kr = k) := fun ⟨h1, h2⟩ => hnr ⟨h1.symm, h2.symm⟩
      simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hir, hrFree, hne']
    · by_cases hiw : i = wSlot
      · have hne' : ¬(Dir.write = d ∧ kw = k) := fun ⟨h1, h2⟩ => hnw ⟨h1.symm, h2.symm⟩
        simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hiw, hne.symm, hwFree, hne']
      · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.dualAdmit, hir, hiw]
  constructor
  · refine ⟨?_, ?_⟩
    · intro d k
      by_cases hdr : d = .read ∧ k = kr
      · obtain ⟨rfl, rfl⟩ := hdr
        have hall := alloc_inv (h.sliceInv .read k) rSlot (hrNotLive .read k)
        apply inv_of_liveEq _ hall
        refine ⟨hlive_r.symm, by simp [PoolTable.slice, PoolTable.dualAdmit, alloc], ?_⟩
        intro i hi
        by_cases hir : i = rSlot
        · simp [PoolTable.slice, PoolTable.dualAdmit, alloc, hir, h.cntExact .read k]
        · have hiw : i ≠ wSlot := by
            intro heq
            rw [heq] at hi
            simp [alloc, PoolTable.slice, hne.symm, hwNotLive .read k] at hi
          simp [PoolTable.slice, PoolTable.dualAdmit, alloc, hir, hiw]
      · by_cases hdw : d = .write ∧ k = kw
        · obtain ⟨rfl, rfl⟩ := hdw
          have hall := alloc_inv (h.sliceInv .write k) wSlot (hwNotLive .write k)
          apply inv_of_liveEq _ hall
          refine ⟨hlive_w.symm, by simp [PoolTable.slice, PoolTable.dualAdmit, alloc], ?_⟩
          intro i hi
          by_cases hiw : i = wSlot
          · simp [PoolTable.slice, PoolTable.dualAdmit, alloc, hiw, hne.symm, h.cntExact .write k]
          · have hir : i ≠ rSlot := by
              intro heq
              rw [heq] at hi
              simp [alloc, PoolTable.slice, hne, hrNotLive .write k] at hi
            simp [PoolTable.slice, PoolTable.dualAdmit, alloc, hir, hiw]
        · apply inv_of_liveEq _ (h.sliceInv d k)
          refine ⟨(hlive_other d k hdr hdw).symm,
                  by simp [PoolTable.slice, PoolTable.dualAdmit, hdr, hdw], ?_⟩
          intro i hi
          have hir : i ≠ rSlot := by
            intro heq; rw [heq] at hi; simp [PoolTable.slice, hrNotLive d k] at hi
          have hiw : i ≠ wSlot := by
            intro heq; rw [heq] at hi; simp [PoolTable.slice, hwNotLive d k] at hi
          simp [PoolTable.slice, PoolTable.dualAdmit, hir, hiw]
    · intro d k
      by_cases hdr : d = .read ∧ k = kr
      · obtain ⟨rfl, rfl⟩ := hdr
        rw [hlive_r, liveCount_set_true _ rSlot (hrNotLive .read k)]
        simp only [PoolTable.dualAdmit, and_self, if_true]
        rw [h.cntExact .read k]
      · by_cases hdw : d = .write ∧ k = kw
        · obtain ⟨rfl, rfl⟩ := hdw
          rw [hlive_w, liveCount_set_true _ wSlot (hwNotLive .write k)]
          simp only [PoolTable.dualAdmit, hdr, if_false, and_self, if_true]
          rw [h.cntExact .write k]
        · rw [hlive_other d k hdr hdw]
          simp only [PoolTable.dualAdmit, hdr, hdw, if_false]
          exact h.cntExact d k
  · have hown1 : (fun i => if i = rSlot then true else t.owned i) wSlot = false := by
      simp [PoolTable.owned, hwFree, hne.symm]
    have hown_eq : (t.dualAdmit rSlot wSlot kr kw).owned =
        fun i => if i = wSlot then true else if i = rSlot then true else t.owned i := by
      funext i
      by_cases hir : i = rSlot
      · simp [PoolTable.owned, PoolTable.dualAdmit, hir, hne]
      · by_cases hiw : i = wSlot
        · simp [PoolTable.owned, PoolTable.dualAdmit, hiw]
        · simp [PoolTable.owned, PoolTable.dualAdmit, hir, hiw]
    rw [hown_eq]
    rw [liveCount_set_true (fun i => if i = rSlot then true else t.owned i) wSlot hown1]
    rw [liveCount_set_true t.owned rSlot (by simp [PoolTable.owned, hrFree])]

/-- Capturing a native read tail into `H[0..1]` transitions a row from `.active` to `.nativeDone`
without altering ordering liveness, ranks, or pool ownership. -/
def PoolTable.markNativeDone {K : Nat} {Key : Type} [DecidableEq Key]
    (t : PoolTable K Key) (slot : Fin K) : PoolTable K Key :=
  { t with phase := fun i => if i = slot then .nativeDone else t.phase i }

theorem markNativeDone_preserves_inv {K : Nat} {Key : Type} [DecidableEq Key]
    {t : PoolTable K Key} (h : PoolInv t) {slot : Fin K} (hact : t.phase slot = .active) :
    PoolInv (t.markNativeDone slot) ∧ (t.markNativeDone slot).owned = t.owned := by
  have hlive : (t.markNativeDone slot).live = t.live := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.live, PoolTable.markNativeDone, his, hact]
    · simp [PoolTable.live, PoolTable.markNativeDone, his]
  have hdk : ∀ d k, (t.markNativeDone slot).dirKeyLive d k = t.dirKeyLive d k := by
    intro d k
    funext i
    unfold PoolTable.dirKeyLive
    rw [hlive]
    rfl
  have hown : (t.markNativeDone slot).owned = t.owned := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.owned, PoolTable.markNativeDone, his, hact]
    · simp [PoolTable.owned, PoolTable.markNativeDone, his]
  refine ⟨⟨?_, ?_⟩, hown⟩
  · intro d k
    have hslice : (t.markNativeDone slot).slice d k = t.slice d k := by
      unfold PoolTable.slice
      rw [hdk d k]
      rfl
    rw [hslice]
    exact h.sliceInv d k
  · intro d k
    rw [hdk d k]
    exact h.cntExact d k

/-- Completing an `ahead = 0` row in order (`orderDone`) retires it from its `(dir, key)` ordering
slice, decrements `ahead` on surviving same-`(dir, key)` rows, decrements `keyCnt`, and keeps the
row owned in `.orderDone` until delayed credit release. -/
def PoolTable.retireOrder {K : Nat} {Key : Type} [DecidableEq Key]
    (t : PoolTable K Key) (slot : Fin K) : PoolTable K Key :=
  let d0 := t.dir slot
  let k0 := t.key slot
  { t with
    phase := fun i => if i = slot then .orderDone else t.phase i
    ahead := fun i =>
      if i = slot then 0
      else if t.dirKeyLive d0 k0 i then t.ahead i - 1
      else t.ahead i
    keyCnt := fun d k =>
      if d = d0 ∧ k = k0 then t.keyCnt d k - 1 else t.keyCnt d k }

theorem retireOrder_preserves_inv {K : Nat} {Key : Type} [DecidableEq Key]
    {t : PoolTable K Key} (h : PoolInv t) {slot : Fin K}
    (hlive : t.live slot = true) (hzero : t.ahead slot = 0) :
    PoolInv (t.retireOrder slot) ∧
    (t.retireOrder slot).owned = t.owned ∧
    liveCount (t.retireOrder slot).delayed = liveCount t.delayed + 1 := by
  let d0 := t.dir slot
  let k0 := t.key slot
  have hdkSlot : t.dirKeyLive d0 k0 slot = true := by
    simp [PoolTable.dirKeyLive, hlive, d0, k0]
  have hnotOrd : t.delayed slot = false := by
    simp [PoolTable.live, PoolTable.delayed] at hlive ⊢
    rcases hlive with h1 | h1 <;> simp [h1]
  have hdk_same : (t.retireOrder slot).dirKeyLive d0 k0 =
      fun i => if i = slot then false else t.dirKeyLive d0 k0 i := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.retireOrder, his]
    · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.retireOrder, his]
  have hdk_other : ∀ d k, ¬(d = d0 ∧ k = k0) →
      (t.retireOrder slot).dirKeyLive d k = t.dirKeyLive d k := by
    intro d k hne
    funext i
    by_cases his : i = slot
    · have hne' : ¬(d0 = d ∧ k0 = k) := fun ⟨h1, h2⟩ => hne ⟨h1.symm, h2.symm⟩
      simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.retireOrder, his, d0, k0, hne']
    · simp [PoolTable.dirKeyLive, PoolTable.live, PoolTable.retireOrder, his]
  have hown : (t.retireOrder slot).owned = t.owned := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.live] at hlive
      rcases hlive with h1 | h1 <;> simp [PoolTable.owned, PoolTable.retireOrder, his, h1]
    · simp [PoolTable.owned, PoolTable.retireOrder, his]
  have hdel : (t.retireOrder slot).delayed =
      fun i => if i = slot then true else t.delayed i := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.delayed, PoolTable.retireOrder, his]
    · simp [PoolTable.delayed, PoolTable.retireOrder, his]
  refine ⟨⟨?_, ?_⟩, hown, ?_⟩
  · intro d k
    by_cases hsame : d = d0 ∧ k = k0
    · obtain ⟨rfl, rfl⟩ := hsame
      have hrel := release_inv (h.sliceInv d0 k0) slot hdkSlot hzero
      apply inv_of_liveEq _ hrel
      refine ⟨hdk_same.symm, rfl, ?_⟩
      intro i hi
      by_cases his : i = slot
      · simp [release, his] at hi
      · have hi' : t.dirKeyLive d0 k0 i = true := by simpa [release, his, PoolTable.slice] using hi
        simp [release, PoolTable.slice, PoolTable.retireOrder, his, hi', d0, k0]
    · apply inv_of_liveEq _ (h.sliceInv d k)
      refine ⟨(hdk_other d k hsame).symm, rfl, ?_⟩
      intro i hi
      have hnot0 : t.dirKeyLive d0 k0 i = false := by
        simp [PoolTable.slice, PoolTable.dirKeyLive] at hi ⊢
        intro _ h1 h2
        exact hsame ⟨hi.2.1.symm.trans h1, hi.2.2.symm.trans h2⟩
      have his : i ≠ slot := by
        intro heq; rw [heq] at hnot0; rw [hdkSlot] at hnot0; cases hnot0
      simp [PoolTable.slice, PoolTable.retireOrder, his, hnot0, d0, k0]
  · intro d k
    by_cases hsame : d = d0 ∧ k = k0
    · obtain ⟨rfl, rfl⟩ := hsame
      have hcnt := liveCount_set_false (t.dirKeyLive d0 k0) slot hdkSlot
      have hex := h.cntExact d0 k0
      rw [hdk_same]
      simp only [PoolTable.retireOrder, and_self, if_true, d0, k0]
      dsimp only [d0, k0] at hcnt hex
      omega
    · rw [hdk_other d k hsame]
      simp only [PoolTable.retireOrder, hsame, if_false, d0, k0]
      exact h.cntExact d k
  · rw [hdel, liveCount_set_true t.delayed slot hnotOrd]

/-- Delayed 1-cycle credit release transitions an `.orderDone` row back to `.free`, preserving
`PoolInv` and reducing both total owned rows and delayed-release rows by 1. -/
def PoolTable.freeDelayed {K : Nat} {Key : Type} [DecidableEq Key]
    (t : PoolTable K Key) (slot : Fin K) : PoolTable K Key :=
  { t with phase := fun i => if i = slot then .free else t.phase i }

theorem freeDelayed_preserves_inv {K : Nat} {Key : Type} [DecidableEq Key]
    {t : PoolTable K Key} (h : PoolInv t) {slot : Fin K} (hord : t.phase slot = .orderDone) :
    PoolInv (t.freeDelayed slot) ∧
    liveCount (t.freeDelayed slot).owned + 1 = liveCount t.owned ∧
    liveCount (t.freeDelayed slot).delayed + 1 = liveCount t.delayed := by
  have hlive : (t.freeDelayed slot).live = t.live := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.live, PoolTable.freeDelayed, his, hord]
    · simp [PoolTable.live, PoolTable.freeDelayed, his]
  have hdk : ∀ d k, (t.freeDelayed slot).dirKeyLive d k = t.dirKeyLive d k := by
    intro d k
    funext i
    unfold PoolTable.dirKeyLive
    rw [hlive]
    rfl
  have hown_eq : (t.freeDelayed slot).owned = fun i => if i = slot then false else t.owned i := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.owned, PoolTable.freeDelayed, his]
    · simp [PoolTable.owned, PoolTable.freeDelayed, his]
  have hdel_eq : (t.freeDelayed slot).delayed = fun i => if i = slot then false else t.delayed i := by
    funext i
    by_cases his : i = slot
    · simp [PoolTable.delayed, PoolTable.freeDelayed, his]
    · simp [PoolTable.delayed, PoolTable.freeDelayed, his]
  refine ⟨⟨?_, ?_⟩, ?_, ?_⟩
  · intro d k
    have hslice : (t.freeDelayed slot).slice d k = t.slice d k := by
      unfold PoolTable.slice
      rw [hdk d k]
      rfl
    rw [hslice]
    exact h.sliceInv d k
  · intro d k
    rw [hdk d k]
    exact h.cntExact d k
  · rw [hown_eq]
    exact liveCount_set_false t.owned slot (by simp [PoolTable.owned, hord])
  · rw [hdel_eq]
    exact liveCount_set_false t.delayed slot (by simp [PoolTable.delayed, hord])

/-- Non-interleaving read ordering maps every read to a single global key (`Unit`), so `same_id_fifo`
directly guarantees strict global FIFO order across all read arrivals. -/
theorem non_interleave_global_fifo {K : Nat} {s : State K} {out : List Nat} (ht : Trace s out) :
    Inv s ∧ StrictlyIncreasing out :=
  same_id_fifo ht

/-- Four pairwise distinct entries satisfying `p` force `liveCount p ≥ 4`. -/
theorem liveCount_ge_four {K : Nat} (p : Fin K → Bool) {a b c d : Fin K}
    (hab : a ≠ b) (hac : a ≠ c) (had : a ≠ d)
    (hbc : b ≠ c) (hbd : b ≠ d) (hcd : c ≠ d)
    (ha : p a = true) (hb : p b = true) (hc : p c = true) (hd : p d = true) :
    4 ≤ liveCount p := by
  let p1 : Fin K → Bool := fun i => if i = a then false else p i
  have h1 : liveCount p1 + 1 = liveCount p := liveCount_set_false p a ha
  have hb1 : p1 b = true := by simp [p1, hab.symm, hb]
  let p2 : Fin K → Bool := fun i => if i = b then false else p1 i
  have h2 : liveCount p2 + 1 = liveCount p1 := liveCount_set_false p1 b hb1
  have hc2 : p2 c = true := by simp [p2, p1, hbc.symm, hac.symm, hc]
  let p3 : Fin K → Bool := fun i => if i = c then false else p2 i
  have h3 : liveCount p3 + 1 = liveCount p2 := liveCount_set_false p2 c hc2
  have hd3 : p3 d = true := by simp [p3, p2, p1, hcd.symm, hbd.symm, had.symm, hd]
  let p4 : Fin K → Bool := fun i => if i = d then false else p3 i
  have h4 : liveCount p4 + 1 = liveCount p3 := liveCount_set_false p3 d hd3
  omega

/-- Completeness of the 4-way oldest-unreceived scan (`ahead ∈ {0, 1, 2, 3}`):
when at most 3 live rows are excluded (at most two buffered tails in `H[0..1]` plus one
`local_active` row), any nonempty unreceived set contains a row with global `ahead < 4`. -/
theorem oldest_unrecv_in_four {K : Nat} {s : State K} (h : Inv s)
    (excl : Fin K → Bool)
    (hexcl : liveCount (fun i => s.valid i && excl i) ≤ 3)
    (hnonempty : ∃ i, s.valid i = true ∧ excl i = false) :
    ∃ m, s.valid m = true ∧ excl m = false ∧ s.ahead m < 4 := by
  by_cases hlt4 : liveCount s.valid < 4
  · obtain ⟨i, hvi, hei⟩ := hnonempty
    exact ⟨i, hvi, hei, Nat.lt_trans (h.bound i hvi) hlt4⟩
  · have hge4 : 4 ≤ liveCount s.valid := by omega
    obtain ⟨i0, hv0, ha0⟩ := h.exact 0 (by omega)
    obtain ⟨i1, hv1, ha1⟩ := h.exact 1 (by omega)
    obtain ⟨i2, hv2, ha2⟩ := h.exact 2 (by omega)
    obtain ⟨i3, hv3, ha3⟩ := h.exact 3 (by omega)
    cases he0 : excl i0
    · exact ⟨i0, hv0, he0, by omega⟩
    · cases he1 : excl i1
      · exact ⟨i1, hv1, he1, by omega⟩
      · cases he2 : excl i2
        · exact ⟨i2, hv2, he2, by omega⟩
        · cases he3 : excl i3
          · exact ⟨i3, hv3, he3, by omega⟩
          · have hne01 : i0 ≠ i1 := fun e => by rw [e] at ha0; omega
            have hne02 : i0 ≠ i2 := fun e => by rw [e] at ha0; omega
            have hne03 : i0 ≠ i3 := fun e => by rw [e] at ha0; omega
            have hne12 : i1 ≠ i2 := fun e => by rw [e] at ha1; omega
            have hne13 : i1 ≠ i3 := fun e => by rw [e] at ha1; omega
            have hne23 : i2 ≠ i3 := fun e => by rw [e] at ha2; omega
            have hfour := liveCount_ge_four (fun i => s.valid i && excl i)
              hne01 hne02 hne03 hne12 hne13 hne23
              (by simp [hv0, he0]) (by simp [hv1, he1])
              (by simp [hv2, he2]) (by simp [hv3, he3])
            omega

/-- Global minimum-rank fallback is unique and automatically respects every key's native frontier:
the unique minimum-`ahead` row among unreceived live rows `u` is strictly older than every other
unreceived row of the same key (and of every other key). -/
theorem min_rank_is_key_frontier {K : Nat} {Key : Type} {s : State K} (h : Inv s)
    (key : Fin K → Key) (u : Fin K → Bool)
    (hsub : ∀ i, u i = true → s.valid i = true)
    {f : Fin K} (huf : u f = true) (hmin : ∀ j, u j = true → s.ahead f ≤ s.ahead j) :
    (∀ g, u g = true → (∀ j, u j = true → s.ahead g ≤ s.ahead j) → g = f) ∧
    (∀ j, u j = true → key j = key f → j ≠ f → s.seq f < s.seq j) := by
  constructor
  · intro g hug hming
    have h1 := hmin g hug
    have h2 := hming f huf
    exact ahead_inj h (hsub g hug) (hsub f huf) (by omega)
  · intro j huj _ hne
    have hle := hmin j huj
    have hneA : s.ahead f ≠ s.ahead j := fun heq =>
      hne (ahead_inj h (hsub j huj) (hsub f huf) heq.symm)
    exact (h.order f j (hsub f huf) (hsub j huj)).mp (by omega)

end TargetOrder
