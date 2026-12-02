import NetlistCheck.NetlistText
import NetlistCheck.Trace

/-!
`netlist_trace NETLIST PLAN STIMULUS TRACE COVERAGE`: run the netlist through
the steps of a stimulus with `Trace` and write the sampled values.

The plan names the driven inputs, the clock inputs, the number of steps, the
sampled signals and the register contents at the start. Each stimulus line is
one step: a hexadecimal mask of the clock inputs that rise, then the value of
each driven input. A step sets the inputs with every clock low, settles
asynchronous resets, samples, raises the clocks of the mask, and settles
asynchronous resets again. The trace has one line `S<step>` per step with the
`always` signals, and a line `N<step>` with the `nets` signals on every step
that `netevery` divides. Values are hexadecimal. Exit 0 on success, 1 with the
reason otherwise.
-/

open NetlistCheck NetlistCheck.Trace

def hexDigit (c : Char) : Option Nat :=
  if '0' ≤ c ∧ c ≤ '9' then some (c.toNat - '0'.toNat)
  else if 'a' ≤ c ∧ c ≤ 'f' then some (c.toNat - 'a'.toNat + 10)
  else if 'A' ≤ c ∧ c ≤ 'F' then some (c.toNat - 'A'.toNat + 10)
  else none

def parseHex (s : String) : Except String Nat := do
  if s.isEmpty then throw "empty hexadecimal number"
  s.foldl (fun acc c => do
    let n ← acc
    match hexDigit c with
    | some d => pure (n * 16 + d)
    | none => throw s!"not a hexadecimal number: {s}") (pure 0)

def hex (n : Nat) : String := String.mk (Nat.toDigits 16 n)

def words (line : String) : List String := (line.splitOn " ").filter (· ≠ "")

/-- A sampled signal: an input or output port, or a value. -/
inductive Signal where
  | port (p : Nat)
  | value (i : Nat)

def signalOf (s : String) : Except String Signal :=
  if s.startsWith "p" then .port <$> natOf (s.drop 1)
  else if s.startsWith "v" then .value <$> natOf (s.drop 1)
  else .error s!"bad signal {s}"

structure Plan where
  inputs : Array Nat := #[]
  clocks : Array Nat := #[]
  steps : Nat := 0
  netEvery : Nat := 0
  always : Array Signal := #[]
  nets : Array Signal := #[]
  init : Array (Nat × Nat) := #[]

def parsePlan (text : String) : Except String Plan := do
  let mut plan : Plan := {}
  let mut ended := false
  let lines := (text.splitOn "\n").filter (· ≠ "")
  if lines.head? != some "plan 1" then throw "expected: plan 1"
  for line in lines.drop 1 do
    if ended then throw "text after end"
    match words line with
    | "inputs" :: ps => plan := { plan with inputs := (← ps.mapM natOf).toArray }
    | "clocks" :: ps => plan := { plan with clocks := (← ps.mapM natOf).toArray }
    | ["steps", n] => plan := { plan with steps := ← natOf n }
    | ["netevery", n] => plan := { plan with netEvery := ← natOf n }
    | "always" :: ss => plan := { plan with always := (← ss.mapM signalOf).toArray }
    | "nets" :: ss => plan := { plan with nets := (← ss.mapM signalOf).toArray }
    | ["init", v, x] => plan := { plan with init := plan.init.push (← natOf v, ← parseHex x) }
    | ["end"] => ended := true
    | _ => throw s!"bad plan line: {line}"
  if !ended then throw "plan without end"
  return plan

/-! ## Coverage of the operations -/

def opName : Op → String
  | .input _ => "input" | .const _ => "constant" | .zext .. => "zero_extend"
  | .ult .. => "unsigned_less" | .not .. => "bit_not" | .and .. => "bit_and"
  | .or .. => "bit_or" | .xor .. => "bit_xor" | .keep .. => "keep" | .select .. => "select"
  | .eq .. => "equal" | .state .. => "state" | .sub .. => "subtract" | .slice .. => "slice"
  | .concat .. => "concat" | .gate .. => "clock_gate"

def msb (w x : Nat) : Bool := w > 0 && x / 2 ^ (w - 1) % 2 == 1

/-- A valuation in which this value tells a common misreading of its
operation from the standard reading. -/
def telling (N : Netlist) (val : Nat → Nat) (i : Nat) (op : Op) : Bool :=
  match op with
  -- signed and unsigned order differ when the top bits differ
  | .ult a b => msb (N.width a) (val a) != msb (N.width a) (val b)
  -- modular and saturating difference differ on a borrow
  | .sub a b => val a < val b
  -- the arms differ and the condition picks one
  | .select _ a b => val a != val b
  -- zero and sign extension differ when the top bit is 1
  | .zext a => msb (N.width a) (val a)
  -- a slice at another offset reads other bits
  | .slice a o => val a >>> N.lit o % 2 ^ N.width i != val a >>> (N.lit o + 1) % 2 ^ N.width i
  -- the two orders of a concatenation differ
  | .concat a b =>
    val a <<< N.width b ||| val b != val b <<< N.width a ||| val a
  -- bitwise and logical negation differ
  | .not a => N.width a > 1 && val a != 0 && val a != 2 ^ N.width a - 1
  -- and, or and xor differ when the operands differ
  | .and a b | .or a b | .xor a b => val a != val b
  -- equality and a narrower comparison differ on a high bit
  | .eq a b => val a != val b && val a % 2 ^ (N.width a - 1) == val b % 2 ^ (N.width a - 1)
  | _ => false

structure Cover where
  first : Array Nat
  toggled : Array Bool
  told : Array Bool

def Cover.add (c : Cover) (N : Netlist) (val : Array Nat) : Cover := Id.run do
  let mut c := c
  for h : i in [0:N.values.size] do
    let x := at! val i
    if !c.toggled[i]! && c.first[i]! != x then c := { c with toggled := c.toggled.set! i true }
    if !c.told[i]! && telling N (at! val) i N.values[i].op then
      c := { c with told := c.told.set! i true }
  return c

def Cover.report (c : Cover) (N : Netlist) : String := Id.run do
  let names := ["input", "constant", "zero_extend", "unsigned_less", "bit_not", "bit_and",
    "bit_or", "bit_xor", "keep", "select", "equal", "state", "subtract", "slice", "concat",
    "clock_gate"]
  let mut out := "operation instances toggled telling\n"
  for name in names do
    let mut n := 0
    let mut t := 0
    let mut d := 0
    for h : i in [0:N.values.size] do
      if opName N.values[i].op == name then
        n := n + 1
        if c.toggled[i]! then t := t + 1
        if c.told[i]! then d := d + 1
    out := out ++ s!"{name} {n} {t} {d}\n"
  return out

/-! ## The run -/

def sample (N : Netlist) (drivers : Array Nat) (inp : Array Nat) (val : Array Nat)
    (sigs : Array Signal) : String :=
  " ".intercalate (sigs.toList.map fun
    | .port p => if (N.ports[p]?.map (·.input)).getD false then hex (at! inp p)
      else hex (at! val (at! drivers p))
    | .value i => hex (at! val i))

def run (netlistText planText stimText : String) (out : IO.FS.Handle) :
    ExceptT String IO Cover := do
  let N ← liftExcept (parseNetlist netlistText)
  if !N.wf then throw "the netlist is not well formed"
  let plan ← liftExcept (parsePlan planText)
  let drivers := N.drivers.foldl (fun a (p, v) => a.set! p v) (Array.replicate N.ports.size 0)
  let fuel := N.states.size + 2
  let mut regs := Array.replicate N.values.size 0
  for (v, x) in plan.init do
    if !(Trace.stateAt N v).isSome then throw s!"init of value {v}, which is not a register"
    if x ≥ 2 ^ N.width v then throw s!"init of value {v} out of range"
    regs := regs.set! v x
  let mut inp := Array.replicate N.ports.size 0
  let lines := (stimText.splitOn "\n").filter (· ≠ "")
  if lines.length != plan.steps then throw s!"{lines.length} stimulus lines for {plan.steps} steps"
  let mut cover : Option Cover := none
  let mut k := 0
  for line in lines do
    let ws := words line
    if ws.length != plan.inputs.size + 1 then throw s!"step {k}: {ws.length} words"
    let mask ← liftExcept (parseHex ws.head!)
    for (p, w) in plan.inputs.toList.zip ws.tail! do
      let x ← liftExcept (parseHex w)
      if x ≥ 2 ^ ((N.ports[p]?.map (·.width)).getD 0) then throw s!"step {k}: input {p} out of range"
      inp := inp.set! p x
    let read := at! inp
    -- Inputs change with every clock low; asynchronous resets act at once.
    let mut val := evalAll N read (at! regs)
    if !N.syncReset then
      let some (r, v) := settle N read fuel regs | throw s!"step {k}: resets do not settle"
      regs := r
      val := v
    out.putStrLn s!"S{k} {sample N drivers inp val plan.always}"
    if plan.netEvery > 0 && k % plan.netEvery == 0 then
      out.putStrLn s!"N{k} {sample N drivers inp val plan.nets}"
    let c := cover.getD ⟨val, Array.replicate N.values.size false,
      Array.replicate N.values.size false⟩
    cover := some (c.add N val)
    -- The clocks of the mask rise together.
    let rise := fun p => (plan.clocks.toList.zipIdx.find? (·.1 == p)).any
      fun (_, j) => mask >>> j % 2 == 1
    regs := next N (at! val) rise regs
    if !N.syncReset then
      let some (r, _) := settle N read fuel regs | throw s!"step {k}: resets do not settle"
      regs := r
    k := k + 1
  return cover.getD ⟨#[], #[], #[]⟩
where
  liftExcept {α} (e : Except String α) : ExceptT String IO α := ExceptT.mk (pure e)

def main (args : List String) : IO UInt32 := do
  match args with
  | [netlist, plan, stim, trace, coverage] =>
    let n ← IO.FS.readFile netlist
    let p ← IO.FS.readFile plan
    let s ← IO.FS.readFile stim
    let N := (parseNetlist n).toOption.getD default
    let result ← IO.FS.withFile trace .write fun h => (run n p s h).run
    match result with
    | .ok c =>
      IO.FS.writeFile coverage (c.report N)
      IO.println s!"PASS {trace}"
      return 0
    | .error e =>
      IO.println s!"FAIL {netlist}: {e}"
      return 1
  | _ =>
    IO.eprintln "usage: netlist_trace NETLIST PLAN STIMULUS TRACE COVERAGE"
    return 2
