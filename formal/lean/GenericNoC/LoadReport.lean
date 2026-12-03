/-
LoadReport: the transfer counts of the link load report (`src/core/link_loads.cpp`).

A link position of `W` bytes carries a packet of `d` bytes that starts at byte `o` of a word. The
position fills each word until the word is full or the packet ends (`fill`). The report counts
`transfers W o d` = ceil((o mod W + d) / W). `fill_eq_transfers` proves that the two agree for
every word, offset and size. A flush ends a transfer early: `transfers_split` proves that a
packet cut at any byte needs at least the transfers of the whole packet, so the contiguous count
is a lower bound. `transfers_le_words` proves that a packet whose target words are sent one for
each transfer is an upper bound when the position word is a multiple of the target word. The
same lemma bounds a cut: a wider word never needs more transfers, so `cut_le_routed` proves the
demand of a cut a lower bound of its routed transfers. `adapter_conserves` proves that the
transfers of a packet carry its bytes on every word, as a width adapter keeps them.
-/
namespace LoadReport

/-- The transfers that the report counts for `d` bytes from byte `o` on words of `W` bytes. -/
def transfers (W o d : Nat) : Nat := (o % W + d + W - 1) / W

/-- The packing rule: a word takes bytes from position `p` until it is full or the packet ends.
`fuel` bounds the recursion and is at least the bytes left. -/
def fill (W : Nat) : Nat → Nat → Nat → Nat
  | 0, _, _ => 0
  | fuel + 1, p, d =>
    if d = 0 then 0 else if d ≤ W - p then 1 else 1 + fill W fuel 0 (d - (W - p))

theorem ceil_one {W x : Nat} (hx : 0 < x) (hle : x ≤ W) : (x + W - 1) / W = 1 := by
  apply Nat.div_eq_of_lt_le <;> omega

theorem ceil_step {W x : Nat} (hW : 0 < W) (hx : W < x) :
    (x + W - 1) / W = 1 + (x - W + W - 1) / W := by
  have h : x + W - 1 = (x - W + W - 1) + W := by omega
  rw [h, Nat.add_div_right _ hW]
  omega

/-- The packing rule from position `p` of a word gives ceil((p + d) / W) transfers. -/
theorem fill_eq (W : Nat) (hW : 0 < W) :
    ∀ fuel p d, p < W → d ≤ fuel → fill W fuel p d = if d = 0 then 0 else (p + d + W - 1) / W := by
  intro fuel
  induction fuel with
  | zero =>
    intro p d _ hd
    have : d = 0 := by omega
    simp [fill, this]
  | succ n ih =>
    intro p d hp hd
    unfold fill
    by_cases h0 : d = 0
    · simp [h0]
    · simp only [h0, if_false]
      by_cases hfit : d ≤ W - p
      · simp only [hfit, if_true]
        exact (ceil_one (by omega) (by omega)).symm
      · simp only [hfit, if_false]
        have hrest : d - (W - p) ≤ n := by omega
        have hne : d - (W - p) ≠ 0 := by omega
        rw [ih 0 (d - (W - p)) hW hrest]
        simp only [hne, if_false]
        rw [ceil_step hW (by omega : W < p + d)]
        have : p + d - W = 0 + (d - (W - p)) := by omega
        rw [this]

/-- The count of the report is the count of the packing rule, for every word, offset and size. -/
theorem fill_eq_transfers (W o d : Nat) (hW : 0 < W) (hd : 0 < d) :
    fill W d (o % W) d = transfers W o d := by
  rw [fill_eq W hW d (o % W) d (Nat.mod_lt _ hW) (Nat.le_refl _)]
  have : d ≠ 0 := by omega
  simp [this, transfers]

theorem le_ceil_mul {W x : Nat} (hW : 0 < W) : x ≤ (x + W - 1) / W * W := by
  have h : (x + W - 1) / W < (x + W - 1) / W + 1 := Nat.lt_succ_self _
  rw [Nat.div_lt_iff_lt_mul hW, Nat.add_mul, Nat.one_mul] at h
  omega

/-- The ceiling of a sum is at most the sum of the ceilings. -/
theorem ceil_add_le (W x b : Nat) (hW : 0 < W) :
    (x + b + W - 1) / W ≤ (x + W - 1) / W + (b + W - 1) / W := by
  have hx := le_ceil_mul (x := x) hW
  have hb := le_ceil_mul (x := b) hW
  have h : (x + b + W - 1) / W < (x + W - 1) / W + (b + W - 1) / W + 1 := by
    rw [Nat.div_lt_iff_lt_mul hW, Nat.add_mul, Nat.add_mul, Nat.one_mul]
    omega
  omega

/-- A flush after `a` bytes ends a transfer early: the two parts need at least the transfers of
the whole packet. So the count without flushes is a lower bound for every flush sequence. -/
theorem transfers_split (W o a b : Nat) (hW : 0 < W) :
    transfers W o (a + b) ≤ transfers W o a + transfers W (o + a) b := by
  unfold transfers
  have h1 := ceil_add_le W (o % W + a) b hW
  have h2 : (b + W - 1) / W ≤ ((o + a) % W + b + W - 1) / W := Nat.div_le_div_right (by omega)
  have h3 : o % W + (a + b) = o % W + a + b := by omega
  rw [h3]
  omega

/-- A word of `T * (k + 1)` bytes never needs more transfers than a word of `T` bytes. With `T`
the target word this is the upper bound of read data with gaps. With `T` a narrower link word it
bounds the demand of a cut by the demand at any link of the cut. -/
theorem transfers_le_words (T k o d : Nat) (hT : 0 < T) (hd : 0 < d) :
    transfers (T * (k + 1)) o d ≤ transfers T o d := by
  unfold transfers
  have hW : 0 < T * (k + 1) := Nat.mul_pos hT (Nat.succ_pos k)
  -- The offset in the wide word is `T * j + r` with `r` the offset in the narrow word.
  have hmod : o % (T * (k + 1)) % T = o % T := Nat.mod_mul_right_mod o T (k + 1)
  have hsplit := Nat.div_add_mod (o % (T * (k + 1))) T
  have hj : o % (T * (k + 1)) / T < k + 1 :=
    (Nat.div_lt_iff_lt_mul hT).mpr (by rw [Nat.mul_comm (k + 1) T]; exact Nat.mod_lt _ hW)
  rw [hmod] at hsplit
  have hn := le_ceil_mul (x := o % T + d) hT
  have hpos : 0 < (o % T + d + T - 1) / T := Nat.div_pos (by omega) hT
  -- n narrow words hold the packet, so n wide words hold it from offset `T * j`, `j ≤ k`.
  have hle : T * (o % (T * (k + 1)) / T) + (o % T + d + T - 1) / T * T ≤
      (o % T + d + T - 1) / T * (T * (k + 1)) := by
    obtain ⟨n, hnv⟩ : ∃ n, (o % T + d + T - 1) / T = n + 1 := ⟨_, (Nat.succ_pred_eq_of_pos hpos).symm⟩
    rw [hnv]
    have hjk : T * (o % (T * (k + 1)) / T) ≤ T * k := Nat.mul_le_mul_left T (by omega)
    have hexp : (n + 1) * (T * (k + 1)) = n * (T * k) + n * T + T * k + T := by
      rw [Nat.add_mul, Nat.mul_add, Nat.mul_add, Nat.one_mul, Nat.mul_one]
      omega
    rw [hexp, Nat.add_mul, Nat.one_mul]
    omega
  have h : (o % (T * (k + 1)) + d + T * (k + 1) - 1) / (T * (k + 1)) <
      (o % T + d + T - 1) / T + 1 := by
    rw [Nat.div_lt_iff_lt_mul hW, Nat.add_mul, Nat.one_mul]
    omega
  omega

theorem sum_map_add (xs : List Nat) (a b : Nat → Nat) :
    (xs.map fun x => a x + b x).sum = (xs.map a).sum + (xs.map b).sum := by
  induction xs with
  | nil => rfl
  | cons x xs ih =>
    simp only [List.map_cons, List.sum_cons, ih]
    omega

theorem sum_map_zero (xs : List Nat) : (xs.map fun _ => 0).sum = 0 := by
  induction xs with
  | nil => rfl
  | cons x xs ih => simp only [List.map_cons, List.sum_cons, ih]

/-- The demand of a link sums the flows that pass it, so the total over the links is the total
over the flows of the transfers on each link of the route. `uses f l` is the transfers that flow
`f` puts on link `l`, zero off its route. -/
theorem attribution (flows links : List Nat) (uses : Nat → Nat → Nat) :
    (links.map fun l => (flows.map fun f => uses f l).sum).sum =
      (flows.map fun f => (links.map fun l => uses f l).sum).sum := by
  induction links with
  | nil => simp only [List.map_nil, List.sum_nil, sum_map_zero]
  | cons l ls ih =>
    simp only [List.map_cons, List.sum_cons, ih]
    exact (sum_map_add flows (fun f => uses f l) (fun f => (ls.map fun l => uses f l).sum)).symm

/-- The bytes of each transfer of the packing rule from position `p` of a word of `W` bytes. -/
def pieces (W : Nat) : Nat → Nat → Nat → List Nat
  | 0, _, _ => []
  | fuel + 1, p, d =>
    if d = 0 then [] else if d ≤ W - p then [d] else (W - p) :: pieces W fuel 0 (d - (W - p))

/-- The packing rule has one piece for each transfer. -/
theorem pieces_length (W : Nat) :
    ∀ fuel p d, (pieces W fuel p d).length = fill W fuel p d := by
  intro fuel
  induction fuel with
  | zero => intro p d; rfl
  | succ n ih =>
    intro p d
    unfold pieces fill
    by_cases h0 : d = 0
    · simp [h0]
    · by_cases hfit : d ≤ W - p
      · simp [h0, hfit]
      · simp only [h0, hfit, if_false, List.length_cons, ih]
        omega

/-- The pieces of a packet carry its bytes. -/
theorem pieces_sum (W : Nat) (hW : 0 < W) :
    ∀ fuel p d, p < W → d ≤ fuel → (pieces W fuel p d).sum = d := by
  intro fuel
  induction fuel with
  | zero =>
    intro p d _ hd
    have : d = 0 := by omega
    simp [pieces, this]
  | succ n ih =>
    intro p d hp hd
    unfold pieces
    by_cases h0 : d = 0
    · simp [h0]
    · by_cases hfit : d ≤ W - p
      · simp [h0, hfit]
      · simp only [h0, hfit, if_false, List.sum_cons]
        rw [ih 0 (d - (W - p)) hW (by omega)]
        omega

/-- A width adapter keeps the useful bytes: the transfers of a packet on a word of `W` bytes and
on a word of `V` bytes carry the same bytes, the bytes of the packet. -/
theorem adapter_conserves (W V o d : Nat) (hW : 0 < W) (hV : 0 < V) :
    (pieces W d (o % W) d).sum = (pieces V d (o % V) d).sum := by
  rw [pieces_sum W hW d (o % W) d (Nat.mod_lt _ hW) (Nat.le_refl _),
    pieces_sum V hV d (o % V) d (Nat.mod_lt _ hV) (Nat.le_refl _)]

/-- The demand of a cut is a lower bound of the transfers that the routes put on its links. Each
flow `f` that crosses the cut passes a link of word `T f`, and the widest word `W` of the cut
links is a multiple of it. `routed f` is the transfers of `f` on the cut links. -/
theorem cut_le_routed (flows : List Nat) (W : Nat) (T k o d routed : Nat → Nat)
    (hT : ∀ f ∈ flows, 0 < T f) (hd : ∀ f ∈ flows, 0 < d f)
    (hW : ∀ f ∈ flows, W = T f * (k f + 1))
    (hr : ∀ f ∈ flows, transfers (T f) (o f) (d f) ≤ routed f) :
    (flows.map fun f => transfers W (o f) (d f)).sum ≤ (flows.map routed).sum := by
  induction flows with
  | nil => simp
  | cons f fs ih =>
    simp only [List.map_cons, List.sum_cons]
    have h1 : transfers W (o f) (d f) ≤ routed f := by
      rw [hW f (by simp)]
      exact Nat.le_trans (transfers_le_words _ _ _ _ (hT f (by simp)) (hd f (by simp)))
        (hr f (by simp))
    have h2 := ih (fun g hg => hT g (by simp [hg])) (fun g hg => hd g (by simp [hg]))
      (fun g hg => hW g (by simp [hg])) (fun g hg => hr g (by simp [hg]))
    omega

/-- The numbers of the manual: 64 bytes on 8-byte words are 8 transfers, and from an unaligned
start on 32-byte words 2 or 3 transfers. -/
example : transfers 8 0 64 = 8 := by decide
example : transfers 32 0 64 = 2 := by decide
example : transfers 32 8 64 = 3 := by decide
example : transfers 16 24 24 = 2 := by decide
/-- The 505 start offsets of the wide example need 1388 transfers on 32-byte words. -/
example : ((List.range 505).map fun k => transfers 32 (8 * k) 64).sum = 1388 := by decide +kernel

end LoadReport
