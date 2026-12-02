/-
  GenericNoC.Import: helpers for generated instance files.

  `tools/gen_instance.py` turns a dependency-graph artifact into a `.lean` file.
  Large tables are stored as chunks of text because a long list literal exhausts
  the elaborator.  Nothing here needs a proof: the parsed list simply is the
  table the certificate is checked against.
-/
import GenericNoC.WormholeFast
import GenericNoC.WormholeDone
import GenericNoC.KernelCert

namespace Wormhole.Import

/-- Parse `u v;u v;` text, appending to `acc`. -/
def scanPairs (acc : Array (Nat × Nat)) (s : String) : Array (Nat × Nat) :=
  let step (st : Array (Nat × Nat) × Nat × Nat) (ch : Char) :=
    let (a, u, cur) := st
    if ch == ' ' then (a, cur, 0)
    else if ch == ';' then (a.push (u, cur), 0, 0)
    else (a, u, cur * 10 + (ch.toNat - 48))
  (s.foldl step (acc, 0, 0)).1

/-- Parse `r;r;` text, appending to `acc`. -/
def scanNats (acc : Array Nat) (s : String) : Array Nat :=
  let step (st : Array Nat × Nat) (ch : Char) :=
    let (a, cur) := st
    if ch == ';' then (a.push cur, 0) else (a, cur * 10 + (ch.toNat - 48))
  (s.foldl step (acc, 0)).1

/-- Parse `a b c;a b c;` text, appending to `acc`. -/
def scanTriples (acc : Array (Nat × Nat × Nat)) (s : String) : Array (Nat × Nat × Nat) :=
  let step (st : Array (Nat × Nat × Nat) × Nat × Nat × Nat) (ch : Char) :=
    let (r, a, b, cur) := st
    if ch == ' ' then (r, b, cur, 0)
    else if ch == ';' then (r.push (a, b, cur), 0, 0, 0)
    else (r, a, b, cur * 10 + (ch.toNat - 48))
  (s.foldl step (acc, 0, 0, 0)).1

def triplesOf (groups : List (List String)) : Array (Nat × Nat × Nat) :=
  groups.foldl (fun a chunks => chunks.foldl scanTriples a) #[]

def pairsOf (groups : List (List String)) : Array (Nat × Nat) :=
  groups.foldl (fun a chunks => chunks.foldl scanPairs a) #[]

def natsOf (groups : List (List String)) : Array Nat :=
  groups.foldl (fun a chunks => chunks.foldl scanNats a) #[]

/-- Look up the node of a pair key in a table sorted by key.  A wrong or missing
    entry can only make coverage fail or connect the wrong nodes, which the check
    against the graph then rejects. -/
def keyNode (arr : Array (Nat × Nat × Nat)) (a b : Nat) : Nat :=
  let rec go : Nat → Nat → Nat → Nat
    | 0, _, _ => 0
    | fuel + 1, lo, hi =>
      if lo < hi then
        let mid := (lo + hi) / 2
        match arr[mid]? with
        | none => 0
        | some (x, y, n) =>
          if x == a && y == b then n
          else if x < a || (x == a && y < b) then go fuel (mid + 1) hi
          else go fuel lo mid
      else 0
  go 64 0 arr.size

/-- Node map of an instance. -/
def nodeMap (heads grants : Array (Nat × Nat × Nat)) : Hold → Nat
  | .head p d => keyNode heads p d
  | .grant o p => keyNode grants o p
  | _ => 0

/-- `keyNode` over a number of 32-bit fields, three per row, for the kernel: it
    reads rows by big-number arithmetic instead of walking a list. -/
def packedNode (lit rows a b : Nat) : Nat :=
  let rec go : Nat → Nat → Nat → Nat
    | 0, _, _ => 0
    | fuel + 1, lo, hi =>
      if lo < hi then
        let mid := (lo + hi) / 2
        let x := EdgeTable.Kernel.fld lit (3 * mid)
        let y := EdgeTable.Kernel.fld lit (3 * mid + 1)
        if x == a && y == b then EdgeTable.Kernel.fld lit (3 * mid + 2)
        else if x < a || (x == a && y < b) then go fuel (mid + 1) hi
        else go fuel lo mid
      else 0
  go 64 0 rows

/-- Node map of a kernel instance. -/
def packedNodeMap (heads headRows grants grantRows : Nat) : Hold → Nat
  | .head p d => packedNode heads headRows p d
  | .grant o p => packedNode grants grantRows o p
  | _ => 0

/-- Pairs from text, as a list. -/
def pairListOf (groups : List (List String)) : List (Nat × Nat) := (pairsOf groups).toList

/-- Numbers from text, as a list. -/
def natListOf (groups : List (List String)) : List Nat := (natsOf groups).toList

/-- Parse `a b c d e;` text into rows by output. -/
def rowsOfText (groups : List (List String)) : Array (List Row) :=
  let step (st : Array (List Row) × List Nat × Nat) (ch : Char) :=
    let (a, fields, cur) := st
    if ch == ' ' then (a, cur :: fields, 0)
    else if ch == ';' then
      match cur :: fields with
      | [other, after, before, input, o] =>
        let grown := if o < a.size then a else
          a ++ Array.replicate (o + 1 - a.size) []
        (grown.modify o (fun l => l ++ [Row.mk input before after other]), [], 0)
      | _ => (a, [], 0)
    else (a, fields, cur * 10 + (ch.toNat - 48))
  (groups.foldl (fun st chunks => chunks.foldl (fun st s => s.foldl step st) st) (#[], [], 0)).1

/-- A set of pairs in a sorted array, as a function.  A false answer can only make
    an instance's claim narrower, and the instance's checks read the same function. -/
def sortedPairSet (arr : Array (Nat × Nat)) (a b : Nat) : Bool :=
  let e := (a, b)
  EdgeTable.searchIn arr e 64 0 arr.size

/-- Upstream lists from `(slot, upstream)` pairs: the empty list where none is given.
    A wrong list fails `wfCheck`. -/
def upsArray (pairs : Array (Nat × Nat)) : Array (List Nat) :=
  let top := pairs.foldl (fun m e => max m e.1) 0 + 1
  pairs.foldl (fun a e => a.modify e.1 (fun l => e.2 :: l)) (Array.replicate top [])

/-- The same for small tables, which the kernel reads. -/
def upsList (pairs : List (Nat × Nat)) (p : Nat) : List Nat :=
  (pairs.filter (fun e => e.1 == p)).map (fun e => e.2)

/-- A set of pairs as a function. -/
def pairSet (l : List (Nat × Nat)) (a b : Nat) : Bool := l.contains (a, b)

/-- A set of numbers as a function. -/
def natSet (l : List Nat) (a : Nat) : Bool := l.contains a

/-- A capacity table by slot.  A slot the table does not list has capacity 1; the
    importer lists every slot of the instance. -/
def capOf (rows : List (Nat × Nat)) (k : Nat) : Nat := (rows.lookup k).getD 1

/-- Every capacity is positive when every listed one is. -/
theorem capOf_pos {rows : List (Nat × Nat)} (h : rows.all (fun r => decide (0 < r.2)) = true)
    (k : Nat) : 0 < capOf rows k := by
  unfold capOf
  cases hl : rows.lookup k with
  | none => decide
  | some v =>
    have hm := Config.lookup_mem hl
    have := List.all_eq_true.1 h _ hm
    simpa using this

/-- The certificate gives the no-cycle statement directly. -/
theorem no_cycle {t : EdgeTable} (h : t.checkRank = true) (u : Nat) : ¬ t.Path u u :=
  fun p => Nat.lt_irrefl _ (EdgeTable.Path.rank_lt h p)

/-- A wait whose rank rises closes no cycle: no chain of waits leads from the
    waiting node back to the awaited one. -/
theorem no_return {t : EdgeTable} (h : t.checkRank = true) {e : Nat × Nat}
    (he : t.edgeOk e = true) : ¬ t.Path e.2 e.1 := by
  intro p
  simp only [EdgeTable.edgeOk, Bool.and_eq_true, decide_eq_true_eq] at he
  exact Nat.lt_asymm (EdgeTable.Path.rank_lt h p) he.2

/-- Closure check over an array of tagged `(u, v, epRule)` triples (`epRule ≠ 0`
    for endpoint rules, `0` for hardware rules). -/
def checkViewClosed (isEp : Nat → Bool) (edges : Array (Nat × Nat × Nat)) : Bool :=
  edges.all fun e => EdgeTable.Kernel.viewEdgeClosed isEp e.1 e.2.1 (e.2.2 != 0)

theorem checkViewClosed_sound {isEp : Nat → Bool} {edges : Array (Nat × Nat × Nat)}
    (h : checkViewClosed isEp edges = true) {u v f : Nat} (hm : (u, v, f) ∈ edges) :
    ((f != 0) = true → isEp u = true ∧ isEp v = true) ∧
    ((f != 0) = false → isEp u = false ∧ isEp v = false) := by
  obtain ⟨i, hi, heq⟩ := Array.mem_iff_getElem.1 hm
  have hall : ∀ (j : Nat) (hj : j < edges.size),
      EdgeTable.Kernel.viewEdgeClosed isEp edges[j].1 edges[j].2.1 (edges[j].2.2 != 0) = true := by
    simpa [checkViewClosed] using h
  have hcl := hall i hi
  rw [heq] at hcl
  cases hf : (f != 0) <;> simp [EdgeTable.Kernel.viewEdgeClosed, hf] at hcl ⊢
  · exact hcl
  · exact hcl

/-- The endpoint-view subgraph induced by `isEp` inherits the full table's rank
    certificate and is therefore acyclic. -/
def endpointViewTable (t : EdgeTable) (isEp : Nat → Bool) : EdgeTable :=
  ⟨t.size, t.edges.filter (fun e => isEp e.1 && isEp e.2), t.rank⟩

theorem endpointView_acyclic {t : EdgeTable} (isEp : Nat → Bool) (h : t.checkRank = true)
    (u : Nat) : ¬ (endpointViewTable t isEp).Path u u := by
  have hsub : (endpointViewTable t isEp).checkRank = true :=
    EdgeTable.checkRank_mono (t := t) (t' := endpointViewTable t isEp) rfl rfl
      (fun e he => (List.mem_filter.1 he).1) h
  exact no_cycle hsub u

end Wormhole.Import
