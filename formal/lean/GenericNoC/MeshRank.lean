/-
MeshRank: the routes of the C++ mesh helper (`src/core/mesh_topology.cpp`) in one graph have no
route wait cycle when the graph takes one dimension order.

`path` copies the two loops of `mesh_path`: one coordinate moves one cell at a time to its goal,
then the other. A wait is two successive links of a route. `rank` gives every link of an `R` by `C`
grid a number that depends on the link and the order of the graph only, not on the route. Every
wait of every path goes to a link of a higher rank (`wait_rises`), so a closed chain of waits
cannot exist (`no_wait_cycle`). The theorems hold for every grid size. A generated table check
(test `mesh_rank_lean`) binds `path` to the paths that the C++ helper returns.
-/
namespace MeshRank

/-- The dimension order of one graph: all X (column) hops first, or all Y (row) hops first. -/
inductive Order where
  | xThenY
  | yThenX
  deriving DecidableEq, Repr

/-- A grid cell. Rows are Y, columns are X. -/
structure Cell where
  row : Nat
  col : Nat
  deriving DecidableEq, Repr

/-- The next coordinate toward `goal`. -/
def step (cur goal : Nat) : Nat := if cur < goal then cur + 1 else cur - 1

/-- The distance of two coordinates, the hop count of one loop. -/
def dist (a b : Nat) : Nat := (a - b) + (b - a)

/-- One loop of `mesh_path`: the cells after `cur` while the coordinate moves to `goal`. `cell`
places the coordinate in the grid. -/
def walk (cell : Nat → Cell) : Nat → Nat → Nat → List Cell
  | 0, _, _ => []
  | fuel + 1, cur, goal =>
    if cur = goal then [] else cell (step cur goal) :: walk cell fuel (step cur goal) goal

/-- The cells of a route from `s` to `t`, as `mesh_path` builds them. -/
def path : Order → Cell → Cell → List Cell
  | .xThenY, s, t =>
    s :: walk (fun c => ⟨s.row, c⟩) (dist s.col t.col) s.col t.col
      ++ walk (fun r => ⟨r, t.col⟩) (dist s.row t.row) s.row t.row
  | .yThenX, s, t =>
    s :: walk (fun r => ⟨r, s.col⟩) (dist s.row t.row) s.row t.row
      ++ walk (fun c => ⟨t.row, c⟩) (dist s.col t.col) s.col t.col

/-- The rank of a link along one dimension of size `n`: rising toward the far end in both
directions. -/
def axisRank (n a b : Nat) : Nat := if a < b then a else (n - 1) - a

/-- The rank of the link from `a` to `b` in a graph of order `o` on an `R` by `C` grid. The links
of the first dimension rank below every link of the second. -/
def rank (o : Order) (R C : Nat) (a b : Cell) : Nat :=
  if a.row = b.row then
    match o with
    | .xThenY => axisRank C a.col b.col
    | .yThenX => (R - 1) + axisRank C a.col b.col
  else
    match o with
    | .xThenY => (C - 1) + axisRank R a.row b.row
    | .yThenX => axisRank R a.row b.row

/-- The ranks of the successive links of a cell list. -/
def linkRanks (f : Cell → Cell → Nat) : List Cell → List Nat
  | a :: b :: rest => f a b :: linkRanks f (b :: rest)
  | _ => []

theorem linkRanks_append (f : Cell → Cell → Nat) (a : Cell) (l m : List Cell) :
    linkRanks f (a :: l ++ m) = linkRanks f (a :: l) ++ linkRanks f ((a :: l).getLast (by simp) :: m) := by
  induction l generalizing a with
  | nil =>
    cases m with
    | nil => simp [linkRanks]
    | cons b m => simp [linkRanks]
  | cons b l ih =>
    have h := ih b
    simp only [List.cons_append] at h ⊢
    simp only [linkRanks, h, List.cons_append, List.getLast_cons_cons]

theorem length_linkRanks (f : Cell → Cell → Nat) (l : List Cell) :
    (linkRanks f l).length = l.length - 1 := by
  induction l with
  | nil => simp [linkRanks]
  | cons a l ih =>
    cases l with
    | nil => simp [linkRanks]
    | cons b l => simp only [linkRanks, List.length_cons] at ih ⊢; omega

theorem getElem_linkRanks (f : Cell → Cell → Nat) (l : List Cell) (i : Nat)
    (h : i < (linkRanks f l).length) :
    (linkRanks f l)[i] =
      f (l[i]'(by rw [length_linkRanks] at h; omega))
        (l[i + 1]'(by rw [length_linkRanks] at h; omega)) := by
  induction l generalizing i with
  | nil => simp [linkRanks] at h
  | cons a l ih =>
    cases l with
    | nil => simp [linkRanks] at h
    | cons b l =>
      cases i with
      | zero => simp [linkRanks]
      | succ i =>
        simp only [linkRanks, List.getElem_cons_succ]
        exact ih i _

/-- The last cell of one loop is the goal. -/
theorem getLast_walk (cell : Nat → Cell) (fuel cur goal : Nat) (h : dist cur goal = fuel) :
    (cell cur :: walk cell fuel cur goal).getLast (by simp) = cell goal := by
  induction fuel generalizing cur with
  | zero =>
    have : cur = goal := by simp only [dist] at h; omega
    simp [walk, this]
  | succ fuel ih =>
    have hne : cur ≠ goal := by intro e; simp [dist, e] at h
    have hd : dist (step cur goal) goal = fuel := by
      simp only [dist, step] at h ⊢; split <;> omega
    simp only [walk, hne, if_false, List.getLast_cons_cons]
    exact ih _ hd

theorem walk_self (cell : Nat → Cell) (fuel goal : Nat) : walk cell fuel goal goal = [] := by
  cases fuel <;> simp [walk]

theorem step_lt {cur goal : Nat} (h : cur < goal) : step cur goal = cur + 1 := by
  simp [step, h]

theorem step_gt {cur goal : Nat} (h : ¬cur < goal) : step cur goal = cur - 1 := by
  simp [step, h]

/-- The links of one loop rise by one rank per hop, from the rank of the first link, and stay
below `base + n - 1`. -/
theorem walk_ranks (f : Cell → Cell → Nat) (cell : Nat → Cell) (n base : Nat)
    (hf : ∀ a b, a < n → b < n → (a + 1 = b ∨ b + 1 = a) → f (cell a) (cell b) = base + axisRank n a b)
    (fuel cur goal : Nat) (hc : cur < n) (hg : goal < n) (h : dist cur goal = fuel) :
    let l := linkRanks f (cell cur :: walk cell fuel cur goal)
    l.Pairwise (· < ·) ∧ ∀ x ∈ l, base + axisRank n cur (step cur goal) ≤ x ∧ x + 1 < base + n := by
  induction fuel generalizing cur with
  | zero =>
    have : cur = goal := by simp only [dist] at h; omega
    simp [walk, linkRanks]
  | succ fuel ih =>
    have hne : cur ≠ goal := by intro e; simp [dist, e] at h
    -- The facts of one hop, east (toward a higher coordinate) or west.
    have hop : step cur goal < n ∧ (cur + 1 = step cur goal ∨ step cur goal + 1 = cur) ∧
        dist (step cur goal) goal = fuel ∧ axisRank n cur (step cur goal) + 1 < n ∧
        (step cur goal ≠ goal → axisRank n (step cur goal) (step (step cur goal) goal) =
          axisRank n cur (step cur goal) + 1) := by
      simp only [dist] at h
      by_cases hlt : cur < goal
      · rw [step_lt hlt]
        have hd : dist (cur + 1) goal = fuel := by simp only [dist]; omega
        have hr : axisRank n cur (cur + 1) = cur := by simp [axisRank]
        refine ⟨by omega, Or.inl rfl, hd, by omega, ?_⟩
        intro hm
        rw [step_lt (by omega), hr]
        simp [axisRank]
      · rw [step_gt hlt]
        have hd : dist (cur - 1) goal = fuel := by simp only [dist]; omega
        have hr : axisRank n cur (cur - 1) = (n - 1) - cur := by
          simp only [axisRank]; rw [if_neg (by omega)]
        refine ⟨by omega, Or.inr (by omega), hd, by omega, ?_⟩
        intro hm
        rw [step_gt (by omega), hr]
        simp only [axisRank]; rw [if_neg (by omega)]; omega
    obtain ⟨hn, hadj, hd, hbound, hnext⟩ := hop
    obtain ⟨hp, hb⟩ := ih (step cur goal) hn hd
    have hfirst := hf cur (step cur goal) hc hn hadj
    intro l
    have hl : l = f (cell cur) (cell (step cur goal))
        :: linkRanks f (cell (step cur goal) :: walk cell fuel (step cur goal) goal) := by
      show linkRanks f (cell cur :: walk cell (fuel + 1) cur goal) = _
      simp only [walk, hne, if_false, linkRanks]
    -- The links after the first: none when the first hop reaches the goal.
    have hrest : ∀ x ∈ linkRanks f (cell (step cur goal) :: walk cell fuel (step cur goal) goal),
        base + axisRank n cur (step cur goal) < x ∧ x + 1 < base + n := by
      intro x hx
      by_cases hm : step cur goal = goal
      · rw [hm, walk_self] at hx; simp [linkRanks] at hx
      · have := hb x hx
        rw [hnext hm] at this
        omega
    rw [hl, hfirst]
    refine ⟨List.pairwise_cons.mpr ⟨fun x hx => (hrest x hx).1, hp⟩, ?_⟩
    intro x hx
    rcases List.mem_cons.mp hx with e | hx
    · subst e; omega
    · have := hrest x hx; omega

/-- Every link rank of a route, in route order, is above all earlier ones. -/
theorem path_ranks (o : Order) (R C : Nat) (s t : Cell)
    (hs : s.row < R ∧ s.col < C) (ht : t.row < R ∧ t.col < C) :
    (linkRanks (rank o R C) (path o s t)).Pairwise (· < ·) := by
  cases o with
  | xThenY =>
    have hx := walk_ranks (rank .xThenY R C) (fun c => ⟨s.row, c⟩) C 0
      (by intro a b _ _ _; simp [rank]) (dist s.col t.col) s.col t.col hs.2 ht.2 rfl
    have hy := walk_ranks (rank .xThenY R C) (fun r => ⟨r, t.col⟩) R (C - 1)
      (by intro a b _ _ hab; simp only [rank]; rw [if_neg (by omega)])
      (dist s.row t.row) s.row t.row hs.1 ht.1 rfl
    have hlast := getLast_walk (fun c => (⟨s.row, c⟩ : Cell)) (dist s.col t.col) s.col t.col rfl
    simp only [path]
    rw [show s = (⟨s.row, s.col⟩ : Cell) from rfl, linkRanks_append]
    simp only at hlast
    rw [hlast]
    refine List.pairwise_append.mpr ⟨hx.1, hy.1, ?_⟩
    intro a ha b hb
    have := (hx.2 a ha).2
    have := (hy.2 b hb).1
    omega
  | yThenX =>
    have hy := walk_ranks (rank .yThenX R C) (fun r => ⟨r, s.col⟩) R 0
      (by intro a b _ _ hab; simp only [rank]; rw [if_neg (by omega)]; omega)
      (dist s.row t.row) s.row t.row hs.1 ht.1 rfl
    have hx := walk_ranks (rank .yThenX R C) (fun c => ⟨t.row, c⟩) C (R - 1)
      (by intro a b _ _ _; simp [rank]) (dist s.col t.col) s.col t.col hs.2 ht.2 rfl
    have hlast := getLast_walk (fun r => (⟨r, s.col⟩ : Cell)) (dist s.row t.row) s.row t.row rfl
    simp only [path]
    rw [show s = (⟨s.row, s.col⟩ : Cell) from rfl, linkRanks_append]
    simp only at hlast
    rw [hlast]
    refine List.pairwise_append.mpr ⟨hy.1, hx.1, ?_⟩
    intro a ha b hb
    have := (hy.2 a ha).2
    have := (hx.2 b hb).1
    omega

/-- A wait of a graph of order `o`: links `a` to `b` and `b` to `c` taken in succession by the
route of some cell pair of the grid. -/
def Wait (o : Order) (R C : Nat) (a b c : Cell) : Prop :=
  ∃ s t : Cell, (s.row < R ∧ s.col < C) ∧ (t.row < R ∧ t.col < C) ∧
    ∃ i : Nat, ∃ h : i + 2 < (path o s t).length,
      (path o s t)[i] = a ∧ (path o s t)[i + 1] = b ∧ (path o s t)[i + 2] = c

/-- Every wait goes to a link of a higher rank. -/
theorem wait_rises (o : Order) (R C : Nat) (a b c : Cell) (w : Wait o R C a b c) :
    rank o R C a b < rank o R C b c := by
  obtain ⟨s, t, hs, ht, i, h, ha, hb, hc⟩ := w
  have hp := List.pairwise_iff_getElem.mp (path_ranks o R C s t hs ht)
  have hl := length_linkRanks (rank o R C) (path o s t)
  have := hp i (i + 1) (by omega) (by omega) (by omega)
  rw [getElem_linkRanks, getElem_linkRanks] at this
  simp only [ha, hb, hc] at this
  exact this

/-- A chain of one or more waits from link `l` to link `m` of one graph. A link is a cell pair. -/
inductive WaitChain (o : Order) (R C : Nat) : Cell × Cell → Cell × Cell → Prop where
  | wait {a b c : Cell} : Wait o R C a b c → WaitChain o R C (a, b) (b, c)
  | trans {l m k : Cell × Cell} : WaitChain o R C l m → WaitChain o R C m k → WaitChain o R C l k

theorem chain_rises (o : Order) (R C : Nat) (l m : Cell × Cell) (h : WaitChain o R C l m) :
    rank o R C l.1 l.2 < rank o R C m.1 m.2 := by
  induction h with
  | wait w => exact wait_rises o R C _ _ _ w
  | trans _ _ ih₁ ih₂ => omega

/-- No closed chain of waits: no link waits, directly or through other links, for itself. -/
theorem no_wait_cycle (o : Order) (R C : Nat) (l : Cell × Cell) : ¬WaitChain o R C l l := by
  intro h
  have := chain_rises o R C l l h
  omega

end MeshRank
