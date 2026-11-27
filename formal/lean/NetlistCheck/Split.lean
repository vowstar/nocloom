import NetlistCheck.Netlist

namespace NetlistCheck.Split

/-- Each value has one owner. Imports list the foreign values read by each
    equation, including the next value, clock and reset of a register. -/
structure Cut where
  components : Nat
  owner : Array Nat
  imports : Array (List Nat)

def Cut.ownerOf (c : Cut) (i : Nat) : Nat := c.owner[i]?.getD c.components

def Cut.importsOf (c : Cut) (i : Nat) : List Nat := c.imports[i]?.getD []

def dependencies (n : Netlist) (i : Nat) : List Nat :=
  match n.op? i with
  | some (.state k) =>
    match n.states[k]? with
    | some s => [s.next, s.clock] ++ s.reset.toList.map Prod.fst
    | none => []
  | some op => op.operands
  | none => []

def Cut.foreign (c : Cut) (n : Netlist) (i : Nat) : List Nat :=
  (dependencies n i).filter fun a => c.ownerOf a != c.ownerOf i

def Cut.check (c : Cut) (n : Netlist) : Bool :=
  n.wf && c.owner.size == n.values.size && c.imports.size == n.values.size &&
  (List.range n.values.size).all fun i =>
    c.ownerOf i < c.components && c.importsOf i == c.foreign n i

theorem cut_sound {c : Cut} {n : Netlist} (ok : c.check n = true) :
    n.wf = true ∧ ∀ i, i < n.values.size →
      c.ownerOf i < c.components ∧
      ∀ a, a ∈ c.importsOf i ↔ a ∈ dependencies n i ∧ c.ownerOf a ≠ c.ownerOf i := by
  simp only [Cut.check, Bool.and_eq_true] at ok
  refine ⟨ok.1.1.1, fun i hi => ?_⟩
  have row := List.all_eq_true.mp ok.2 i (List.mem_range.mpr hi)
  simp only [Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at row
  refine ⟨row.1, fun a => ?_⟩
  rw [row.2, Cut.foreign, List.mem_filter]
  simp

/-- Write a component's view of its signals as a function indexed by owner
    and netlist value. Equality is required only at declared imports. -/
def Connected (c : Cut) (n : Netlist) (read : Nat → Nat → Nat) : Prop :=
  ∀ i, i < n.values.size → ∀ a ∈ c.importsOf i, read (c.ownerOf i) a = read (c.ownerOf a) a

def Cut.merge (c : Cut) (read : Nat → Nat → Nat) (i : Nat) : Nat :=
  read (c.ownerOf i) i

theorem connected_read {c : Cut} {n : Netlist} {read : Nat → Nat → Nat}
    (connected : Connected c n read) (ok : c.check n = true)
    {i a : Nat} (hi : i < n.values.size) (uses : a ∈ dependencies n i) :
    read (c.ownerOf i) a = c.merge read a := by
  by_cases owner : c.ownerOf a = c.ownerOf i
  · simp [Cut.merge, owner]
  · exact connected i hi _ ((cut_sound ok).2 i hi |>.2 a |>.2 ⟨uses, owner⟩)

private theorem evalValue_congr {n : Netlist} {inp leaf left right : Nat → Nat}
    {i : Nat} {v : Value} (h : ∀ a ∈ v.op.operands, left a = right a) :
    n.evalValue inp leaf left i v = n.evalValue inp leaf right i v := by
  cases v with
  | mk width op =>
    cases op <;> simp_all [Op.operands]

/-- Each component computes the same operations from its local signal view.
    The joined valuation computes the original combinational circuit. -/
theorem compose_values {c : Cut} {n : Netlist} {inp : Nat → Nat} {read : Nat → Nat → Nat}
    (ok : c.check n = true) (connected : Connected c n read)
    (localEq : ∀ i v, n.values[i]? = some v →
      read (c.ownerOf i) i = n.evalValue inp (c.merge read) (read (c.ownerOf i)) i v) :
    ∀ i, i < n.values.size → c.merge read i = n.eval inp (c.merge read) i := by
  intro i
  induction i using Nat.strongRecOn with
  | ind i ih =>
    intro hi
    have row : n.values[i]? = some n.values[i] := Array.getElem?_eq_getElem hi
    have wf := (cut_sound ok).1
    simp only [Netlist.wf, Bool.and_eq_true] at wf
    have valid := List.all_eq_true.mp wf.1.1.1.2 i (List.mem_range.mpr hi)
    rw [row] at valid
    simp only [Netlist.valueOk, Bool.and_eq_true] at valid
    rw [Cut.merge, localEq _ _ row, Netlist.eval, row]
    apply evalValue_congr
    intro a ha
    have lt : a < i := of_decide_eq_true (List.all_eq_true.mp valid.1.1.2 a ha)
    have dep : a ∈ dependencies n i := by
      simp only [dependencies, Netlist.op?, row, Option.map_some]
      cases hop : n.values[i].op <;> simp_all [Op.operands]
    rw [dif_pos lt, ← ih a lt (Nat.lt_trans lt hi)]
    exact connected_read connected ok hi dep

/-- The update a component computes from its view of a register's inputs.
    Clock sampling occurs at the caller's selected rising edge. -/
def update (read : Nat → Nat) (s : State) : Nat :=
  match s.reset with
  | some (r, init) => if read r = 0 then init else read s.next
  | none => read s.next

private theorem update_congr {s : State} {a b : Nat → Nat}
    (same : ∀ i ∈ [s.next, s.clock] ++ s.reset.toList.map Prod.fst, a i = b i) :
    update a s = update b s := by
  have data := same s.next (by simp)
  cases h : s.reset with
  | none => simpa [update, h] using data
  | some reset =>
    obtain ⟨r, init⟩ := reset
    have reset := same r (by simp [h])
    simp [update, h, reset, data]

private theorem state_facts {n : Netlist} (wf : n.wf = true) {s : State}
    (mem : s ∈ n.states.toList) :
    ∃ k, n.states[k]? = some s ∧ n.stateOk k s = true := by
  obtain ⟨k, hk, row⟩ := List.mem_iff_getElem.mp mem
  have kw : k < n.states.size := by simpa using hk
  have row' : n.states[k]? = some s := by simpa [Array.getElem?_eq_getElem kw] using row
  simp only [Netlist.wf, Bool.and_eq_true] at wf
  have sw := List.all_eq_true.mp wf.1.1.2 k (List.mem_range.mpr kw)
  exact ⟨k, row', by simpa only [row'] using sw⟩

private theorem dependencies_in_range {n : Netlist} (wf : n.wf = true) {s : State}
    (mem : s ∈ n.states.toList) :
    ∀ a ∈ [s.next, s.clock] ++ s.reset.toList.map Prod.fst, a < n.values.size := by
  obtain ⟨_, _, sw⟩ := state_facts wf mem
  simp only [Netlist.stateOk, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at sw
  intro a ha
  rcases List.mem_append.mp ha with hd | hr
  · simp only [List.mem_cons, List.not_mem_nil, or_false] at hd
    rcases hd with rfl | rfl
    · exact sw.1.1.1.1.2
    · exact sw.1.1.2
  · cases r : s.reset with
    | none => simp [r] at hr
    | some reset =>
      obtain ⟨i, v⟩ := reset
      simp only [r, Option.toList_some, List.map_cons, List.map_nil, List.mem_singleton] at hr
      subst a
      have := sw.2
      simp only [r, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at this
      exact this.1.1

/-- Glue the register updates of components that sample the same edge. Each
    register and each cross-component input is anchored to a netlist index. -/
theorem compose_updates {c : Cut} {n : Netlist} {read : Nat → Nat → Nat}
    {next : Nat → Nat} (ok : c.check n = true) (connected : Connected c n read)
    (localStep : ∀ s ∈ n.states.toList,
      next s.output = update (read (c.ownerOf s.output)) s) :
    ∀ s ∈ n.states.toList, next s.output = update (c.merge read) s := by
  intro s mem
  obtain ⟨k, row, valid⟩ := state_facts (cut_sound ok).1 mem
  simp only [Netlist.stateOk, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at valid
  have out := valid.1.1.1.1.1.1
  have op := valid.1.1.1.1.1.2
  rw [localStep s mem]
  apply update_congr
  intro a ha
  apply connected_read connected ok out
  simpa [dependencies, op, row] using ha

/-- Compose local combinational equations and register updates on one rising edge. -/
theorem compose_edge {c : Cut} {n : Netlist} {inp next : Nat → Nat} {read : Nat → Nat → Nat}
    (ok : c.check n = true) (connected : Connected c n read)
    (localEq : ∀ i v, n.values[i]? = some v →
      read (c.ownerOf i) i = n.evalValue inp (c.merge read) (read (c.ownerOf i)) i v)
    (localStep : ∀ s ∈ n.states.toList, next s.output = update (read (c.ownerOf s.output)) s) :
    ∀ s ∈ n.states.toList, next s.output = update (n.eval inp (c.merge read)) s := by
  intro s mem
  rw [compose_updates ok connected localStep s mem]
  exact update_congr (fun i hi =>
    compose_values ok connected localEq i (dependencies_in_range (cut_sound ok).1 mem i hi))

end NetlistCheck.Split
