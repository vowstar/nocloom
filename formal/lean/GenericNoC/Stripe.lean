/-
Address stripes. A region of global addresses is dealt round robin to `N` members in
stripes of `G` bytes. `a` is the byte offset from the region base. The member index is
`a / G % N`, the member offset is `a / (G N) * G + a % G`, and `inverse` puts a member
index and a member offset back to the region offset. The theorems state that this is a
bijection between the region and the members' compact local intervals, that the bit
slices of a power-of-two shape give the same values, where packets must be cut, and
when a whole cache line stays on one member.
-/
namespace Stripe

/-- Member index of region offset `a`. -/
def member (N G a : Nat) : Nat := a / G % N

/-- Member offset of region offset `a`: the stripe round and the byte in the stripe. -/
def offset (N G a : Nat) : Nat := a / (G * N) * G + a % G

/-- Region offset of member offset `m` on member `h`. -/
def inverse (N G h m : Nat) : Nat := (m / G * N + h) * G + m % G

private theorem div_split {G q r : Nat} (hr : r < G) : (q * G + r) / G = q := by
  have hg : 0 < G := Nat.lt_of_le_of_lt (Nat.zero_le r) hr
  rw [Nat.add_comm, Nat.add_mul_div_right _ _ hg, Nat.div_eq_of_lt hr, Nat.zero_add]

private theorem mod_split {G q r : Nat} (hr : r < G) : (q * G + r) % G = r := by
  rw [Nat.add_comm, Nat.add_mul_mod_self_right, Nat.mod_eq_of_lt hr]

private theorem offset_div {N G a : Nat} (hg : 0 < G) : offset N G a / G = a / G / N := by
  rw [offset, div_split (Nat.mod_lt a hg), Nat.div_div_eq_div_mul]

private theorem offset_mod {N G a : Nat} (hg : 0 < G) : offset N G a % G = a % G := by
  rw [offset, mod_split (Nat.mod_lt a hg)]

private theorem inverse_div {N G h m : Nat} (hg : 0 < G) :
    inverse N G h m / G = m / G * N + h := by
  rw [inverse, div_split (Nat.mod_lt m hg)]

private theorem inverse_mod {N G h m : Nat} (hg : 0 < G) : inverse N G h m % G = m % G := by
  rw [inverse, mod_split (Nat.mod_lt m hg)]

/-- Every region offset has a member index below `N`. -/
theorem member_lt {N : Nat} (G a : Nat) (hn : 0 < N) : member N G a < N :=
  Nat.mod_lt _ hn

/-- A region of `size` bytes, a multiple of `G N`, gives each member `size / N` bytes. -/
theorem offset_lt {N G a size : Nat} (hn : 0 < N) (hg : 0 < G) (hs : G * N ∣ size)
    (ha : a < size) : offset N G a < size / N := by
  obtain ⟨k, rfl⟩ := hs
  have hq : a / (G * N) < k :=
    (Nat.div_lt_iff_lt_mul (Nat.mul_pos hg hn)).2 (by rw [Nat.mul_comm k]; exact ha)
  have hsize : G * N * k / N = k * G := by
    rw [Nat.mul_comm G N, Nat.mul_assoc, Nat.mul_div_cancel_left _ hn, Nat.mul_comm]
  have hr : a % G < G := Nat.mod_lt a hg
  have hle : (a / (G * N) + 1) * G ≤ k * G := Nat.mul_le_mul_right G hq
  rw [hsize, offset]
  rw [Nat.add_mul, Nat.one_mul] at hle
  omega

/-- The inverse of the member index and member offset is the region offset. -/
theorem inverse_left {N G : Nat} (a : Nat) (hg : 0 < G) :
    inverse N G (member N G a) (offset N G a) = a := by
  rw [inverse, offset_div hg, offset_mod hg, member, Nat.div_add_mod', Nat.div_add_mod']

/-- A member index below `N` and any member offset come back from their inverse. -/
theorem inverse_right {N G h m : Nat} (hg : 0 < G) (hh : h < N) :
    member N G (inverse N G h m) = h ∧ offset N G (inverse N G h m) = m := by
  have hn : 0 < N := Nat.lt_of_le_of_lt (Nat.zero_le h) hh
  have hround : (m / G * N + h) / N = m / G := by
    rw [Nat.add_comm, Nat.add_mul_div_right _ _ hn, Nat.div_eq_of_lt hh, Nat.zero_add]
  constructor
  · rw [member, inverse_div hg, Nat.add_comm, Nat.add_mul_mod_self_right, Nat.mod_eq_of_lt hh]
  · rw [offset, ← Nat.div_div_eq_div_mul, inverse_div hg, hround, inverse_mod hg,
      Nat.div_add_mod']

/-- The inverse of a member and an offset inside the member interval is inside the region. -/
theorem inverse_lt {N G h m size : Nat} (hg : 0 < G) (hs : G * N ∣ size) (hh : h < N)
    (hm : m < size / N) : inverse N G h m < size := by
  obtain ⟨k, rfl⟩ := hs
  have hn : 0 < N := Nat.lt_of_le_of_lt (Nat.zero_le h) hh
  have hsize : G * N * k / N = k * G := by
    rw [Nat.mul_comm G N, Nat.mul_assoc, Nat.mul_div_cancel_left _ hn, Nat.mul_comm]
  rw [hsize] at hm
  have hq : m / G < k := (Nat.div_lt_iff_lt_mul hg).2 hm
  have hround : m / G * N + h < k * N := by
    have := Nat.mul_le_mul_right N hq
    rw [Nat.succ_mul] at this
    omega
  have hle : (m / G * N + h + 1) * G ≤ k * N * G := Nat.mul_le_mul_right G hround
  have hr : m % G < G := Nat.mod_lt m hg
  rw [inverse]
  rw [Nat.add_mul, Nat.one_mul] at hle
  have heq : G * N * k = k * N * G := by
    rw [Nat.mul_comm G N, Nat.mul_right_comm, Nat.mul_comm N k]
  omega

/-- Two region offsets with the same member index and member offset are equal. -/
theorem unique_owner {N G a b : Nat} (hg : 0 < G) (hm : member N G a = member N G b)
    (ho : offset N G a = offset N G b) : a = b := by
  rw [← inverse_left (N := N) a hg, ← inverse_left (N := N) b hg, hm, ho]

/-- Four members, 256-byte stripes: region offsets 0x340 and 0x740 are both on member 3, at
member offsets 0x40 and 0x140. -/
theorem example_offsets :
    member 4 256 0x340 = 3 ∧ offset 4 256 0x340 = 0x40 ∧
      member 4 256 0x740 = 3 ∧ offset 4 256 0x740 = 0x140 := by decide

/-! ## Bit slices of a power-of-two shape

With `N = 2 ^ k`, `G = 2 ^ g` and a region base aligned to `G N`, the member index is the
address bits `[g + k - 1 : g]`, the member offset is the address bits above `g + k` joined
to the bits below `g`, and the inverse inserts the member index between them.
-/

private theorem or_low {x y n : Nat} (hy : y < 2 ^ n) : x <<< n ||| y = x * 2 ^ n + y := by
  rw [← Nat.shiftLeft_add_eq_or_of_lt hy, Nat.shiftLeft_eq]

theorem member_bits (k g a : Nat) : member (2 ^ k) (2 ^ g) a = (a >>> g) % 2 ^ k := by
  rw [member, Nat.shiftRight_eq_div_pow]

theorem offset_bits (k g a : Nat) :
    offset (2 ^ k) (2 ^ g) a = (a >>> (g + k)) <<< g ||| a % 2 ^ g := by
  rw [or_low (Nat.mod_lt a (Nat.two_pow_pos g)), Nat.shiftRight_eq_div_pow, Nat.pow_add, offset]

theorem inverse_bits {k g h m : Nat} (hh : h < 2 ^ k) :
    inverse (2 ^ k) (2 ^ g) h m = ((m >>> g) <<< k ||| h) <<< g ||| m % 2 ^ g := by
  rw [or_low (Nat.mod_lt m (Nat.two_pow_pos g)), or_low hh, Nat.shiftRight_eq_div_pow, inverse]

/-- A region base aligned to `G N` leaves the member bits of the global address unchanged. -/
theorem member_global {k g base x : Nat} (hb : 2 ^ g * 2 ^ k ∣ base) (hx : base ≤ x) :
    member (2 ^ k) (2 ^ g) (x - base) = (x >>> g) % 2 ^ k := by
  obtain ⟨c, rfl⟩ := hb
  obtain ⟨a, rfl⟩ : ∃ a, x = 2 ^ g * 2 ^ k * c + a := ⟨x - 2 ^ g * 2 ^ k * c, by omega⟩
  have hg : 0 < 2 ^ g := Nat.two_pow_pos g
  rw [Nat.add_sub_cancel_left, member_bits, Nat.shiftRight_eq_div_pow, Nat.shiftRight_eq_div_pow,
    Nat.mul_assoc, Nat.mul_add_div hg, Nat.mul_comm (2 ^ k) c, Nat.add_comm (c * 2 ^ k),
    Nat.add_mul_mod_self_right]

/-- The member offset of a global address in an aligned region: the round bits minus the
region's round bits, joined to the bits below `g`. -/
theorem offset_global {k g base x : Nat} (hb : 2 ^ g * 2 ^ k ∣ base) (hx : base ≤ x) :
    offset (2 ^ k) (2 ^ g) (x - base) =
      (x >>> (g + k) - base >>> (g + k)) <<< g ||| x % 2 ^ g := by
  obtain ⟨c, rfl⟩ := hb
  obtain ⟨a, rfl⟩ : ∃ a, x = 2 ^ g * 2 ^ k * c + a := ⟨x - 2 ^ g * 2 ^ k * c, by omega⟩
  have hp : 0 < 2 ^ g * 2 ^ k := Nat.mul_pos (Nat.two_pow_pos g) (Nat.two_pow_pos k)
  have hlow : (2 ^ g * 2 ^ k * c + a) % 2 ^ g = a % 2 ^ g := by
    rw [Nat.mul_assoc, Nat.add_comm, Nat.add_mul_mod_self_left]
  rw [Nat.add_sub_cancel_left, offset_bits, hlow, Nat.shiftRight_eq_div_pow,
    Nat.shiftRight_eq_div_pow, Nat.shiftRight_eq_div_pow, Nat.pow_add, Nat.mul_add_div hp,
    Nat.mul_div_cancel_left _ hp, Nat.add_sub_cancel_left]

/-- The same slices on bit vectors: the member index is `extractLsb' g k`. -/
theorem member_bitvec {w : Nat} (k g : Nat) (a : BitVec w) :
    (a.extractLsb' g k).toNat = member (2 ^ k) (2 ^ g) a.toNat := by
  rw [BitVec.extractLsb'_toNat, member_bits]

/-- The member offset is the bits above `g + k` joined to the bits below `g`. -/
theorem offset_bitvec {w k g : Nat} (a : BitVec w) (hw : g + k ≤ w) :
    (a.extractLsb' (g + k) (w - (g + k)) ++ a.extractLsb' 0 g).toNat =
      offset (2 ^ k) (2 ^ g) a.toNat := by
  have hhigh : a.toNat >>> (g + k) % 2 ^ (w - (g + k)) = a.toNat >>> (g + k) := by
    apply Nat.mod_eq_of_lt
    rw [Nat.shiftRight_eq_div_pow, Nat.div_lt_iff_lt_mul (Nat.two_pow_pos _), ← Nat.pow_add,
      Nat.sub_add_cancel hw]
    exact a.isLt
  rw [BitVec.toNat_append, BitVec.extractLsb'_toNat, BitVec.extractLsb'_toNat, hhigh,
    Nat.shiftRight_zero, offset_bits]

/-- The inverse inserts the member index `h` between bit `g - 1` and bit `g` of `m`. -/
theorem inverse_bitvec {v k g : Nat} (h : BitVec k) (m : BitVec v) (hv : g ≤ v) :
    (m.extractLsb' g (v - g) ++ h ++ m.extractLsb' 0 g).toNat =
      inverse (2 ^ k) (2 ^ g) h.toNat m.toNat := by
  have hhigh : m.toNat >>> g % 2 ^ (v - g) = m.toNat >>> g := by
    apply Nat.mod_eq_of_lt
    rw [Nat.shiftRight_eq_div_pow, Nat.div_lt_iff_lt_mul (Nat.two_pow_pos _), ← Nat.pow_add,
      Nat.sub_add_cancel hv]
    exact m.isLt
  rw [BitVec.toNat_append, BitVec.toNat_append, BitVec.extractLsb'_toNat,
    BitVec.extractLsb'_toNat, hhigh, Nat.shiftRight_zero, inverse_bits h.isLt]

/-- The bit slices of a 64-bit address equal the division formulas. -/
theorem bits_equal {k g : Nat} (a : BitVec 64) (hw : g + k ≤ 64) :
    (a.extractLsb' g k).toNat = member (2 ^ k) (2 ^ g) a.toNat ∧
      (a.extractLsb' (g + k) (64 - (g + k)) ++ a.extractLsb' 0 g).toNat =
        offset (2 ^ k) (2 ^ g) a.toNat :=
  ⟨member_bitvec k g a, offset_bitvec a hw⟩

/-! ## Packet cuts

Two neighbouring bytes can share a packet only when they share a member and their member
offsets are neighbours. With at least two members this holds exactly when the second byte
does not start a stripe. So the stripe cuts of a burst are the multiples of `G` inside it.
-/

/-- Byte `a + 1` continues byte `a` on the same member at the next local address. -/
def continues (N G a : Nat) : Prop :=
  member N G (a + 1) = member N G a ∧ offset N G (a + 1) = offset N G a + 1

theorem cut_points {N G : Nat} (a : Nat) (hn : 2 ≤ N) (hg : 0 < G) :
    continues N G a ↔ (a + 1) % G ≠ 0 := by
  have hstep := Nat.div_add_mod' a G
  have hr := Nat.mod_lt a hg
  rcases (by omega : a % G + 1 < G ∨ a % G + 1 = G) with hc | hc
  · -- Inside a stripe: same stripe number, next byte of the stripe.
    have he : a + 1 = a / G * G + (a % G + 1) := by omega
    have hq : (a + 1) / G = a / G := by rw [he, div_split hc]
    have hmod : (a + 1) % G = a % G + 1 := by rw [he, mod_split hc]
    have hround : (a + 1) / (G * N) = a / (G * N) := by
      rw [← Nat.div_div_eq_div_mul, ← Nat.div_div_eq_div_mul, hq]
    refine ⟨fun _ => by omega, fun _ => ⟨by rw [member, member, hq], ?_⟩⟩
    rw [offset, offset, hround, hmod, Nat.add_assoc]
  · -- `a + 1` starts the next stripe, which belongs to the next member.
    have he : a + 1 = (a / G + 1) * G + 0 := by rw [Nat.add_mul, Nat.one_mul]; omega
    have hq : (a + 1) / G = a / G + 1 := by rw [he, div_split hg]
    have hmod : (a + 1) % G = 0 := by rw [he, mod_split hg]
    refine ⟨fun ⟨hm, _⟩ => ?_, fun hz => absurd hmod hz⟩
    have hn0 : 0 < N := by omega
    have h1 : 1 % N = 1 := Nat.mod_eq_of_lt (by omega)
    rw [member, member, hq, Nat.add_mod, h1] at hm
    have hlt := Nat.mod_lt (a / G) hn0
    by_cases hlast : a / G % N + 1 < N
    · rw [Nat.mod_eq_of_lt hlast] at hm
      omega
    · have heq : a / G % N + 1 = N := by omega
      rw [heq, Nat.mod_self] at hm
      omega

/-- Bytes of one stripe sit on one member at consecutive local addresses. -/
theorem same_stripe {N G s a : Nat} (hsa : s ≤ a) (hst : a / G = s / G) :
    member N G a = member N G s ∧ offset N G a = offset N G s + (a - s) := by
  have hround : a / (G * N) = s / (G * N) := by
    rw [← Nat.div_div_eq_div_mul, ← Nat.div_div_eq_div_mul, hst]
  have ha := Nat.div_add_mod' a G
  have hs := Nat.div_add_mod' s G
  refine ⟨by rw [member, member, hst], ?_⟩
  rw [offset, offset, hround, hst] at *
  rw [hst] at ha
  omega

/-! ## Whole cache lines

A stripe that is a multiple of the line size, with the region base aligned to the line,
keeps every aligned line on one member. Without it, a line can span two members.
-/

/-- The cache line rule: `L` is a power of two that divides `G` and the region base. -/
def WholeLines (G L base : Nat) : Prop := (∃ l, L = 2 ^ l) ∧ L ∣ G ∧ L ∣ base

theorem whole_line {N G L base x0 x : Nat} (hg : 0 < G) (hw : WholeLines G L base)
    (hx0 : L ∣ x0) (hb : base ≤ x0) (hlo : x0 ≤ x) (hhi : x < x0 + L) :
    member N G (x - base) = member N G (x0 - base) := by
  obtain ⟨_, ⟨d, rfl⟩, ⟨e, he⟩⟩ := hw
  obtain ⟨f, hf⟩ := hx0
  have hl : 0 < L := by
    rcases Nat.eq_zero_or_pos L with h | h
    · subst h; simp at hg
    · exact h
  -- The line start is a multiple of `L` past the base, so it sits at least `L` below a stripe end.
  have hline : (x0 - base) % (L * d) + L ≤ L * d := by
    have hsub : x0 - base = L * (f - e) := by rw [hf, he, Nat.mul_sub]
    have hmod : L * (f - e) % (L * d) = L * ((f - e) % d) := Nat.mul_mod_mul_left L _ _
    have hd : 0 < d := Nat.pos_of_ne_zero (by rintro rfl; simp at hg)
    have hlt : (f - e) % d + 1 ≤ d := Nat.mod_lt _ hd
    rw [hsub, hmod]
    have := Nat.mul_le_mul_left L hlt
    rw [Nat.mul_add, Nat.mul_one] at this
    exact this
  have hq : (x - base) / (L * d) = (x0 - base) / (L * d) := by
    have hd := Nat.div_add_mod' (x0 - base) (L * d)
    have hlt : (x - base) - (x0 - base) / (L * d) * (L * d) < L * d := by omega
    have hge : (x0 - base) / (L * d) * (L * d) ≤ x - base := by omega
    obtain ⟨t, ht⟩ : ∃ t, x - base = (x0 - base) / (L * d) * (L * d) + t :=
      ⟨x - base - (x0 - base) / (L * d) * (L * d), by omega⟩
    rw [ht] at hlt ⊢
    rw [Nat.add_comm, Nat.add_mul_div_right _ _ hg, Nat.div_eq_of_lt (by omega), Nat.zero_add]
  rw [member, member, hq]

/-- The rule matters: with two members, 32-byte stripes and 64-byte lines, the first line
does not stay on one member, because byte 32 goes to member 1. -/
theorem split_line : ¬ ∀ x, x < 64 → member 2 32 x = member 2 32 0 := by
  intro h
  exact absurd (h 32 (by decide)) (by decide)

theorem split_line_breaks_rule : ¬ WholeLines 32 64 0 := by
  rintro ⟨_, ⟨d, hd⟩, _⟩
  omega

end Stripe
