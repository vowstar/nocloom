import NetlistCheck.SymbolicRun

/-!
# Named ports and the endpoint assumptions of the direct AXI4 pair

Endpoint assumptions are stated on input port values by port name. Each one
has a formula over the netlist values that read those ports, and
`singleBeat_eval` shows that the formula holds whenever the stated assumption
does.
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

variable {n : Netlist}

/-- The first port named `name`. -/
def portIndex (n : Netlist) (name : String) : Option Nat :=
  n.ports.findIdx? (·.name == name)

/-- The value of port `name` among the input values, cut to the port width. -/
def inputPort (n : Netlist) (inp : Nat → Nat) (name : String) : Nat :=
  match portIndex n name with
  | some p => (BitVec.ofNat ((n.ports[p]?.map (·.width)).getD 0) (inp p)).toNat
  | none => 0

/-- The netlist value that reads input port `name`. -/
def inputValue (n : Netlist) (name : String) : Option Nat :=
  match portIndex n name with
  | some p => (List.range n.values.size).find? fun i => n.op? i == some (.input p)
  | none => none

theorem inputValue_eval (hwf : n.wf = true) {name : String} {i : Nat}
    (h : inputValue n name = some i) (inp cur : Nat → Nat) :
    n.eval inp cur i = inputPort n inp name := by
  unfold inputValue at h
  unfold inputPort
  split at h
  · rename_i p hp
    have hf := List.find?_some h
    have hm := List.mem_of_find?_eq_some h
    simp only [beq_iff_eq] at hf
    have hi := List.mem_range.mp hm
    obtain ⟨v, hv, hop⟩ : ∃ v, n.values[i]? = some v ∧ v.op = .input p := by
      unfold Netlist.op? at hf
      cases hv : n.values[i]? with
      | none => simp [hv] at hf
      | some v => exact ⟨v, rfl, by simpa [hv] using hf⟩
    have hok := valueOk_wf hwf hv
    obtain ⟨port, hport, hw⟩ := input_port hok hop
    rw [Netlist.eval, hv]
    rcases v with ⟨w, op⟩
    simp only at hop hw
    subst hop
    simp [Netlist.evalValue, hport, hw]
  · simp at h

/-- `name` holds `k`, as a formula. Unknown names give `false`. -/
def portIs (n : Netlist) (name : String) (k : Nat) : Formula :=
  match inputValue n name with
  | some i => .literal (.is (.now i) k)
  | none => .const false

def implies (a b : Formula) : Formula := .gate .or (.not a) b

theorem portIs_eval (hwf : n.wf = true) {name : String} {i : Nat} (h : inputValue n name = some i)
    (k : Nat) (e : Edge) : Formula.eval n e (portIs n name k) = (inputPort n e.inp name == k) := by
  simp [portIs, h, Formula.eval, Atom.eval, Sig.value, inputValue_eval hwf h]

/-- The source issues single-beat transactions: AR and AW carry length 0 and
    W carries last. -/
def SingleBeat (n : Netlist) (src : String) (inp : Nat → Nat) : Prop :=
  (inputPort n inp (src ++ "arvalid") = 1 → inputPort n inp (src ++ "arlen") = 0) ∧
  (inputPort n inp (src ++ "awvalid") = 1 → inputPort n inp (src ++ "awlen") = 0) ∧
  (inputPort n inp (src ++ "wvalid") = 1 → inputPort n inp (src ++ "wlast") = 1)

def singleBeatPorts : List (String × String × Nat) :=
  [("arvalid", "arlen", 0), ("awvalid", "awlen", 0), ("wvalid", "wlast", 1)]

def singleBeat (n : Netlist) (src : String) : Formula :=
  singleBeatPorts.foldr
    (fun (valid, field, k) rest =>
      .gate .and (implies (portIs n (src ++ valid) 1) (portIs n (src ++ field) k)) rest)
    (.const true)

/-- Every port the assumption names is read by a netlist value. -/
def singleBeatOk (n : Netlist) (src : String) : Bool :=
  singleBeatPorts.all fun (valid, field, _) =>
    (inputValue n (src ++ valid)).isSome && (inputValue n (src ++ field)).isSome

theorem implies_eval (hwf : n.wf = true) {e : Edge} {a b : String} {ka kb : Nat}
    (ha : (inputValue n a).isSome = true) (hb : (inputValue n b).isSome = true)
    (h : inputPort n e.inp a = ka → inputPort n e.inp b = kb) :
    Formula.eval n e (implies (portIs n a ka) (portIs n b kb)) = true := by
  obtain ⟨i, hi⟩ := Option.isSome_iff_exists.mp ha
  obtain ⟨j, hj⟩ := Option.isSome_iff_exists.mp hb
  have ea := portIs_eval hwf hi ka e
  have eb := portIs_eval hwf hj kb e
  simp only [Formula.eval] at ea eb
  simp only [implies, Formula.eval, BoolExpr.eval, Gate.eval, ea, eb]
  by_cases hk : inputPort n e.inp a = ka <;> simp [hk, h]

theorem singleBeat_eval (hwf : n.wf = true) {src : String} (ok : singleBeatOk n src = true)
    {e : Edge} (h : SingleBeat n src e.inp) : Formula.eval n e (singleBeat n src) = true := by
  simp only [singleBeatOk, singleBeatPorts, List.all_cons, List.all_nil, Bool.and_true,
    Bool.and_eq_true] at ok
  obtain ⟨⟨ar1, ar2⟩, ⟨aw1, aw2⟩, ⟨w1, w2⟩⟩ := ok
  have e1 := implies_eval hwf ar1 ar2 h.1
  have e2 := implies_eval hwf aw1 aw2 h.2.1
  have e3 := implies_eval hwf w1 w2 h.2.2
  simp only [Formula.eval] at e1 e2 e3
  simp [singleBeat, singleBeatPorts, Formula.eval, BoolExpr.eval, Gate.eval, e1, e2, e3]

/-- Admission stated on named ports: the reset input is low on the first edge
    and high afterwards, and the source issues single-beat transactions. -/
theorem Certificate.admits {m : TransactionRefinement.Map} (c : Certificate n m) {r : Run n}
    {rst src : String} (reset : inputValue n rst = some c.reset)
    (env : c.env = singleBeat n src) (ports : singleBeatOk n src = true)
    (start : inputPort n (r.inp 0) rst = 0) (high : ∀ t, 1 ≤ t → inputPort n (r.inp t) rst = 1)
    (single : ∀ t, 1 ≤ t → SingleBeat n src (r.inp t)) : c.Admits r where
  start := by rw [inputValue_eval c.wf reset]; exact start
  high t ht := by rw [inputValue_eval c.wf reset]; exact high t ht
  env t ht := by rw [env]; exact singleBeat_eval c.wf ports (single t ht)


/-- A bit of an invariant: bit `b` of register value `i`, or a ghost bit. -/
inductive Cell where
  | reg (i b : Nat)
  | ghost (g : Nat)

def Cell.formula : Cell → Formula
  | .reg i b => .literal (.bit (.now i) b)
  | .ghost g => .literal (.ghost g)

/-- Neighbours joined by `and`, in order. Tail recursive, so long lists do
    not exhaust the interpreter's stack. -/
def pairUp (acc : List Formula) : List Formula → List Formula
  | f :: g :: rest => pairUp (.gate .and f g :: acc) rest
  | [f] => (f :: acc).reverse
  | [] => acc.reverse

/-- The conjunction of `fs` as a tree of depth about `log2 fs.length`, so that
    the functions that walk a formula recurse only that deep. -/
def andTree : Nat → List Formula → Formula
  | _, [] => .const true
  | _, [f] => f
  | 0, fs => fs.foldr (.gate .and) (.const true)
  | fuel + 1, fs => andTree fuel (pairUp [] fs)

/-- An invariant in clause form: each literal is a cell and the value it takes. -/
def clauseFormula (clauses : List (List (Cell × Bool))) : Formula :=
  andTree 64 (clauses.map fun c =>
    c.foldr (fun (cell, pol) r => .gate .or (if pol then cell.formula else .not cell.formula) r)
      (.const false))

/-- The endpoint and reset assumptions on a run: reset input `rst` is low on
    the first edge and high afterwards, and the source with port prefix `src`
    issues single-beat transactions on every later edge. -/
structure Admitted (n : Netlist) (rst src : String) (r : Run n) : Prop where
  start : inputPort n (r.inp 0) rst = 0
  high : ∀ t, 1 ≤ t → inputPort n (r.inp t) rst = 1
  single : ∀ t, 1 ≤ t → SingleBeat n src (r.inp t)

open NetlistCheck.ReadRefinement Wormhole.ReadRefinement in
/-- The run maps to a run of the transport model from its empty state. Cycle
    `t` of the map is edge `t + 1` of the run. Every model position steps by
    `Wormhole.Step`, and at each cycle the model holds the circuit's read and
    write contexts. The map observes internal hand-offs and the two context
    registers, not the AXI ports. -/
def Refines (n : Netlist) (m : TransactionRefinement.Map) {cfg : Wormhole.Config} {p : Path}
    (valid : p.Valid cfg) (r : Run n) : Prop :=
  ∃ hw : TransactionRefinement.Run n m,
    (∀ t, hw.inputs t = r.inp (t + 1) ∧ hw.current t = r.cur (t + 1)) ∧
    run valid hw.cycles 0 = Wormhole.St.empty ∧
    (∀ u, Wormhole.Step cfg (run valid hw.cycles u) (run valid hw.cycles (u + 1))) ∧
    (∀ t, Matches p (run valid hw.cycles (position valid hw.cycles t)) (hw.cycles.occupied t)
      (hw.cycles.token t))

open NetlistCheck.ReadRefinement Wormhole.ReadRefinement in
theorem Certificate.rtl {m : TransactionRefinement.Map} (c : Certificate n m) {rst src : String}
    (reset : inputValue n rst = some c.reset) (env : c.env = singleBeat n src)
    (ports : singleBeatOk n src = true) {cfg : Wormhole.Config} {p : Path} (valid : p.Valid cfg)
    (r : Run n) (adm : Admitted n rst src r) : Refines n m valid r := by
  have a := c.admits reset env ports adm.start adm.high adm.single
  obtain ⟨init, steps, matching⟩ := c.refines a valid
  exact ⟨c.transactions r a, fun _ => ⟨rfl, rfl⟩, init, steps, matching⟩

end NetlistCheck.Symbolic
