/-
  GenericNoC.ComponentBuffer: capacity, admission and release duties of a
  response buffer declared on an external component's initiator port.

  Moving a response wait to the next request requires every arriving response
  to find room without waiting for the awaited transfer. Ordinary reads and
  writes reserve one kind of storage. An AXI atomic request returning data
  reserves both kinds in one admission step:

    1. Admission (`reserve_before_request`): before issuing a read whose
       response takes `sz` bytes (`0 < sz ≤ minReadBytes`), the component
       reserves `sz` bytes from free read capacity.  Before issuing a write,
       the component reserves one entry from free write-response capacity
       (`minWriteResponses ≥ 1`); write responses (such as AXI B) are never
       counted as zero storage. Before issuing an atomic AW that returns data,
       the component reserves all its R bytes and one B entry together.
    2. Arrival: an arriving response turns its reserved read bytes or write
       entry into occupied room in `held`.
    3. Release (`after_awaited_transfer`): `Step.release` models retiring a
       response from `held` after the awaited transfer takes it (the model does
       not represent the external `waits_for` channel itself).
    4. Capacity: `readCap ≥ minReadBytes` and `writeCap ≥ minWriteResponses`,
       so an empty buffer can always admit a maximum-size read (when reads are
       supported) and a write (when writes are supported). Joint admission
       uses both bounds at once.

  The theorems below prove that under these duties every arriving read or write
  response fits (`response_always_fits`, `run_response_never_waits`), and an
  empty buffer can admit any read up to `minReadBytes` (`can_admit_max_read`)
  and any write (`can_admit_write`). The joint step adds independently
  arriving R and B responses to the same invariant. Countermodels show that
  checking B room alone can overflow R storage and that dropping
  reservation (`StepNoReserve`), releasing a reservation before the response
  arrives (`StepEarlyRelease`), or sizing either read or write capacity below
  its minimum breaks those properties.
-/

namespace ComponentBuffer

/-- Buffer parameters for one buffered initiator response wait.
    `readCap` and `minReadBytes` size read-response payload storage in bytes.
    `writeCap` and `minWriteResponses` size write-response storage in entries
    (for example AXI B entries, which carry no read data payload). -/
structure Config where
  readCap : Nat
  minReadBytes : Nat
  writeCap : Nat
  minWriteResponses : Nat
  deriving DecidableEq, Repr

/-- Storage cost of one response. Read responses occupy a positive
    number of data bytes; write responses occupy one write-response entry and
    are never counted as zero storage. -/
inductive Response where
  | read (bytes : Nat)
  | write
  deriving DecidableEq, Repr

def Response.readBytes : Response → Nat
  | .read n => n
  | .write => 0

def Response.writeEntries : Response → Nat
  | .read _ => 0
  | .write => 1

def readSum (xs : List Response) : Nat :=
  xs.foldr (fun r acc => r.readBytes + acc) 0

def writeSum (xs : List Response) : Nat :=
  xs.foldr (fun r acc => r.writeEntries + acc) 0

theorem readSum_cons (r : Response) (rs : List Response) :
    readSum (r :: rs) = r.readBytes + readSum rs := rfl

theorem writeSum_cons (r : Response) (rs : List Response) :
    writeSum (r :: rs) = r.writeEntries + writeSum rs := rfl

/-- Buffer accounting state:
    - `readReserved` / `readOccupied`: bytes reserved for pending reads / held by arrived reads
    - `writeReserved` / `writeOccupied`: entries reserved for pending writes / held by arrived writes
    - `pending`: responses of open in-flight requests
    - `held`: arrived responses currently stored awaiting release -/
structure State where
  readReserved : Nat
  readOccupied : Nat
  writeReserved : Nat
  writeOccupied : Nat
  pending : List Response
  held : List Response
  deriving DecidableEq, Repr

def State.empty : State := ⟨0, 0, 0, 0, [], []⟩

/-- Accounting invariant maintained by every compliant step. -/
def Inv (cfg : Config) (s : State) : Prop :=
  s.readReserved = readSum s.pending ∧
  s.readOccupied = readSum s.held ∧
  s.readReserved + s.readOccupied ≤ cfg.readCap ∧
  s.writeReserved = writeSum s.pending ∧
  s.writeOccupied = writeSum s.held ∧
  s.writeReserved + s.writeOccupied ≤ cfg.writeCap

/-- Compliant single-step transitions of a reserving response buffer.
    `release` retires a response from `held` after the awaited transfer; the
    external `waits_for` channel itself is outside this model. -/
inductive Step (cfg : Config) : State → State → Prop where
  | admitRead {s : State} {sz : Nat}
      (hpos : 0 < sz)
      (hsz : sz ≤ cfg.minReadBytes)
      (hroom : s.readReserved + s.readOccupied + sz ≤ cfg.readCap) :
      Step cfg s ⟨s.readReserved + sz, s.readOccupied, s.writeReserved, s.writeOccupied,
                  Response.read sz :: s.pending, s.held⟩
  | admitWrite {s : State}
      (hwr : 1 ≤ cfg.minWriteResponses)
      (hroom : s.writeReserved + s.writeOccupied + 1 ≤ cfg.writeCap) :
      Step cfg s ⟨s.readReserved, s.readOccupied, s.writeReserved + 1, s.writeOccupied,
                  Response.write :: s.pending, s.held⟩
  | admitAtomic {s : State} {sz : Nat}
      (hpos : 0 < sz) (hsz : sz ≤ cfg.minReadBytes)
      (hwr : 1 ≤ cfg.minWriteResponses)
      (hread : s.readReserved + s.readOccupied + sz ≤ cfg.readCap)
      (hwrite : s.writeReserved + s.writeOccupied + 1 ≤ cfg.writeCap) :
      Step cfg s ⟨s.readReserved + sz, s.readOccupied, s.writeReserved + 1, s.writeOccupied,
                  Response.read sz :: Response.write :: s.pending, s.held⟩
  | arrive {s : State} {pre post : List Response} {r : Response}
      (hp : s.pending = pre ++ r :: post) :
      Step cfg s ⟨s.readReserved - r.readBytes, s.readOccupied + r.readBytes,
                  s.writeReserved - r.writeEntries, s.writeOccupied + r.writeEntries,
                  pre ++ post, r :: s.held⟩
  | release {s : State} {pre post : List Response} {r : Response}
      (hh : s.held = pre ++ r :: post) :
      Step cfg s ⟨s.readReserved, s.readOccupied - r.readBytes,
                  s.writeReserved, s.writeOccupied - r.writeEntries,
                  s.pending, pre ++ post⟩
  | idle {s : State} :
      Step cfg s s

private theorem le_readSum_of_mem {r : Response} {xs : List Response} (h : r ∈ xs) :
    r.readBytes ≤ readSum xs := by
  induction xs with
  | nil => cases h
  | cons y ys ih =>
    rw [readSum_cons]
    cases List.mem_cons.1 h with
    | inl hry => subst hry; omega
    | inr hmem => have := ih hmem; omega

private theorem le_writeSum_of_mem {r : Response} {xs : List Response} (h : r ∈ xs) :
    r.writeEntries ≤ writeSum xs := by
  induction xs with
  | nil => cases h
  | cons y ys ih =>
    rw [writeSum_cons]
    cases List.mem_cons.1 h with
    | inl hry => subst hry; omega
    | inr hmem => have := ih hmem; omega

private theorem readSum_append_cons (pre post : List Response) (r : Response) :
    readSum (pre ++ r :: post) = readSum (pre ++ post) + r.readBytes := by
  induction pre with
  | nil => simp [readSum_cons]; omega
  | cons y ys ih => simp [readSum_cons, ih]; omega

private theorem writeSum_append_cons (pre post : List Response) (r : Response) :
    writeSum (pre ++ r :: post) = writeSum (pre ++ post) + r.writeEntries := by
  induction pre with
  | nil => simp [writeSum_cons]; omega
  | cons y ys ih => simp [writeSum_cons, ih]; omega

theorem inv_empty (cfg : Config) : Inv cfg State.empty := by
  simp [Inv, State.empty, readSum, writeSum]

theorem inv_step {cfg : Config} {s s' : State} (hinv : Inv cfg s) (hstep : Step cfg s s') :
    Inv cfg s' := by
  obtain ⟨hrres, hrocc, hrcap, hwres, hwocc, hwcap⟩ := hinv
  cases hstep with
  | @admitRead sz _ _ hroom =>
    refine ⟨?_, hrocc, ?_, ?_, hwocc, hwcap⟩
    · simp only [readSum_cons, Response.readBytes]; omega
    · dsimp only; omega
    · simp only [writeSum_cons, Response.writeEntries]; omega
  | @admitWrite _ hroom =>
    refine ⟨?_, hrocc, hrcap, ?_, hwocc, ?_⟩
    · simp only [readSum_cons, Response.readBytes]; omega
    · simp only [writeSum_cons, Response.writeEntries]; omega
    · dsimp only; omega
  | @admitAtomic sz _ _ _ hread hwrite =>
    refine ⟨?_, hrocc, ?_, ?_, hwocc, ?_⟩
    · simp only [readSum_cons, Response.readBytes]; omega
    · dsimp only; omega
    · simp only [writeSum_cons, Response.writeEntries]; omega
    · dsimp only; omega
  | @arrive pre post r hp =>
    have hrsum : readSum s.pending = readSum (pre ++ post) + r.readBytes := by
      rw [hp]; exact readSum_append_cons pre post r
    have hwsum : writeSum s.pending = writeSum (pre ++ post) + r.writeEntries := by
      rw [hp]; exact writeSum_append_cons pre post r
    refine ⟨?_, ?_, ?_, ?_, ?_, ?_⟩
    · dsimp only; omega
    · dsimp only; rw [readSum_cons]; omega
    · dsimp only; omega
    · dsimp only; omega
    · dsimp only; rw [writeSum_cons]; omega
    · dsimp only; omega
  | @release pre post r hh =>
    have hrsum : readSum s.held = readSum (pre ++ post) + r.readBytes := by
      rw [hh]; exact readSum_append_cons pre post r
    have hwsum : writeSum s.held = writeSum (pre ++ post) + r.writeEntries := by
      rw [hh]; exact writeSum_append_cons pre post r
    refine ⟨hrres, ?_, ?_, hwres, ?_, ?_⟩
    · dsimp only; omega
    · dsimp only; omega
    · dsimp only; omega
    · dsimp only; omega
  | idle =>
    exact ⟨hrres, hrocc, hrcap, hwres, hwocc, hwcap⟩

theorem inv_run {cfg : Config} {s : Nat → State} (h0 : s 0 = State.empty)
    (hs : ∀ n, Step cfg (s n) (s (n + 1))) (n : Nat) : Inv cfg (s n) := by
  induction n with
  | zero => rw [h0]; exact inv_empty cfg
  | succ k ih => exact inv_step ih (hs k)

/-- Every in-flight read or write response already has reserved room, so when it
    arrives the buffer holds it without backpressuring the initiator response channel. -/
theorem response_always_fits {cfg : Config} {s : State} (hinv : Inv cfg s)
    {r : Response} (hp : r ∈ s.pending) :
    s.readOccupied + r.readBytes ≤ cfg.readCap ∧
    s.writeOccupied + r.writeEntries ≤ cfg.writeCap := by
  obtain ⟨hrres, _, hrcap, hwres, _, hwcap⟩ := hinv
  have hrle : r.readBytes ≤ readSum s.pending := le_readSum_of_mem hp
  have hwle : r.writeEntries ≤ writeSum s.pending := le_writeSum_of_mem hp
  exact ⟨by omega, by omega⟩

/-- Along any compliant run from an empty buffer, every arriving response fits. -/
theorem run_response_never_waits {cfg : Config} {s : Nat → State}
    (h0 : s 0 = State.empty) (hs : ∀ n, Step cfg (s n) (s (n + 1)))
    (n : Nat) {r : Response} (hp : r ∈ (s n).pending) :
    (s n).readOccupied + r.readBytes ≤ cfg.readCap ∧
    (s n).writeOccupied + r.writeEntries ≤ cfg.writeCap :=
  response_always_fits (inv_run h0 hs n) hp

/-- With `readCap ≥ minReadBytes`, an empty buffer can admit any read request up
    to the initiator's largest read response size. -/
theorem can_admit_max_read {cfg : Config} (hcap : cfg.minReadBytes ≤ cfg.readCap)
    {sz : Nat} (hpos : 0 < sz) (hsz : sz ≤ cfg.minReadBytes) :
    ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.read sz] := by
  refine ⟨⟨sz, 0, 0, 0, [Response.read sz], []⟩, ?_, rfl⟩
  have hroom : State.empty.readReserved + State.empty.readOccupied + sz ≤ cfg.readCap := by
    simp [State.empty]; omega
  simpa [State.empty] using Step.admitRead (cfg := cfg) (s := State.empty) hpos hsz hroom

/-- With `writeCap ≥ minWriteResponses` and `1 ≤ minWriteResponses`, an empty
    buffer can admit a write request (reserving one write-response entry). -/
theorem can_admit_write {cfg : Config} (hwr : 1 ≤ cfg.minWriteResponses)
    (hcap : cfg.minWriteResponses ≤ cfg.writeCap) :
    ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.write] := by
  refine ⟨⟨0, 0, 1, 0, [Response.write], []⟩, ?_, rfl⟩
  have hroom : State.empty.writeReserved + State.empty.writeOccupied + 1 ≤ cfg.writeCap := by
    simp [State.empty]; omega
  simpa [State.empty] using Step.admitWrite (cfg := cfg) (s := State.empty) hwr hroom

/-- A data-returning atomic AW can use both minimum capacities at once.
    Each response fits independently of which one arrives first. -/
theorem can_admit_atomic {cfg : Config} (hread : cfg.minReadBytes ≤ cfg.readCap)
    (hwrite : cfg.minWriteResponses ≤ cfg.writeCap) (hwr : 1 ≤ cfg.minWriteResponses)
    {sz : Nat} (hpos : 0 < sz) (hsz : sz ≤ cfg.minReadBytes) :
    ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.read sz, Response.write] ∧
      s'.readOccupied + sz ≤ cfg.readCap ∧ s'.writeOccupied + 1 ≤ cfg.writeCap := by
  let admitted : State := ⟨sz, 0, 1, 0, [Response.read sz, Response.write], []⟩
  have hr : State.empty.readReserved + State.empty.readOccupied + sz ≤ cfg.readCap := by
    simp [State.empty]; omega
  have hw : State.empty.writeReserved + State.empty.writeOccupied + 1 ≤ cfg.writeCap := by
    simp [State.empty]; omega
  have step : Step cfg State.empty admitted := by
    simpa [State.empty, admitted, Nat.zero_add] using
      Step.admitAtomic (cfg := cfg) (s := State.empty) hpos hsz hwr hr hw
  have inv := inv_step (inv_empty cfg) step
  have readFits := response_always_fits inv (r := Response.read sz) (by simp [admitted])
  have writeFits := response_always_fits inv (r := Response.write) (by simp [admitted])
  exact ⟨admitted, step, rfl, readFits.1, writeFits.2⟩

/-! ### Duty-violation countermodels (each breaks one premise) -/

/-- Variant without admission reservation: reads and writes enter without checking room. -/
inductive StepNoReserve (cfg : Config) : State → State → Prop where
  | admitRead {s : State} {sz : Nat} (hpos : 0 < sz) (hsz : sz ≤ cfg.minReadBytes) :
      StepNoReserve cfg s ⟨s.readReserved + sz, s.readOccupied, s.writeReserved, s.writeOccupied,
                           Response.read sz :: s.pending, s.held⟩
  | admitWrite {s : State} (hwr : 1 ≤ cfg.minWriteResponses) :
      StepNoReserve cfg s ⟨s.readReserved, s.readOccupied, s.writeReserved + 1, s.writeOccupied,
                           Response.write :: s.pending, s.held⟩
  | admitAtomicCheckingWriteOnly {s : State} {sz : Nat}
      (hpos : 0 < sz) (hsz : sz ≤ cfg.minReadBytes)
      (hwr : 1 ≤ cfg.minWriteResponses)
      (hwrite : s.writeReserved + s.writeOccupied + 1 ≤ cfg.writeCap) :
      StepNoReserve cfg s
        ⟨s.readReserved + sz, s.readOccupied, s.writeReserved + 1, s.writeOccupied,
          Response.read sz :: Response.write :: s.pending, s.held⟩
  | arrive {s : State} {pre post : List Response} {r : Response}
      (hp : s.pending = pre ++ r :: post) :
      StepNoReserve cfg s ⟨s.readReserved - r.readBytes, s.readOccupied + r.readBytes,
                           s.writeReserved - r.writeEntries, s.writeOccupied + r.writeEntries,
                           pre ++ post, r :: s.held⟩

/-- An outstanding read can fill R storage while B is free. Checking only
    B room admits an atomic AW whose R cannot fit. -/
theorem atomic_checking_write_only_overflows :
    ∃ s₁ s₂ s₃,
      Step ⟨4, 4, 1, 1⟩ State.empty s₁ ∧ Step ⟨4, 4, 1, 1⟩ s₁ s₂ ∧
      StepNoReserve ⟨4, 4, 1, 1⟩ s₂ s₃ ∧
      Response.read 4 ∈ s₃.pending ∧ 4 < s₃.readOccupied + 4 := by
  let issued : State := ⟨4, 0, 0, 0, [Response.read 4], []⟩
  let arrived : State := ⟨0, 4, 0, 0, [], [Response.read 4]⟩
  let atomic : State := ⟨4, 4, 1, 0, [Response.read 4, Response.write], [Response.read 4]⟩
  refine ⟨issued, arrived, atomic, ?_, ?_, ?_, by simp [atomic], by decide⟩
  · exact Step.admitRead (sz := 4) (by decide) (by decide) (by decide)
  · exact Step.arrive (pre := []) (post := []) (r := Response.read 4) rfl
  · exact StepNoReserve.admitAtomicCheckingWriteOnly (sz := 4)
      (by decide) (by decide) (by decide) (by decide)

/-- Without admission reservation, `Inv` is not preserved across a step. -/
theorem not_inv_step_no_reserve :
    ¬ (∀ cfg s s', Inv cfg s → StepNoReserve cfg s s' → Inv cfg s') := by
  intro h
  let cfg : Config := ⟨0, 0, 1, 1⟩
  let s1 : State := ⟨0, 0, 1, 0, [Response.write], []⟩
  let s2 : State := ⟨0, 0, 2, 0, [Response.write, Response.write], []⟩
  have hinv1 : Inv cfg s1 := by
    simp [Inv, cfg, s1, readSum, writeSum, Response.readBytes, Response.writeEntries]
  have hstep : StepNoReserve cfg s1 s2 := by
    simpa [cfg, s1, s2] using StepNoReserve.admitWrite (cfg := cfg) (s := s1) (Nat.le_refl 1)
  have hinv2 := h cfg s1 s2 hinv1 hstep
  obtain ⟨_, _, _, _, _, hwcap⟩ := hinv2
  simp [cfg, s2] at hwcap

/-- Without reservation, two read responses can exceed read capacity so the second must wait. -/
theorem no_reserve_read_overflows {cap : Nat} (hpos : 0 < cap) :
    ∃ s1 s2 s3,
      StepNoReserve ⟨cap, cap, 0, 0⟩ State.empty s1 ∧
      StepNoReserve ⟨cap, cap, 0, 0⟩ s1 s2 ∧
      StepNoReserve ⟨cap, cap, 0, 0⟩ s2 s3 ∧
      Response.read cap ∈ s3.pending ∧ cap < s3.readOccupied + cap := by
  let cfg : Config := ⟨cap, cap, 0, 0⟩
  let s1 : State := ⟨cap, 0, 0, 0, [Response.read cap], []⟩
  let s2 : State := ⟨cap + cap, 0, 0, 0, [Response.read cap, Response.read cap], []⟩
  let s3 : State := ⟨cap + cap - cap, cap, 0, 0, [Response.read cap], [Response.read cap]⟩
  refine ⟨s1, s2, s3, ?_, ?_, ?_, ?_, ?_⟩
  · simpa [cfg, s1, State.empty] using
      StepNoReserve.admitRead (cfg := cfg) (s := State.empty) hpos (Nat.le_refl cap)
  · simpa [cfg, s1, s2] using
      StepNoReserve.admitRead (cfg := cfg) (s := s1) hpos (Nat.le_refl cap)
  · simpa [cfg, s2, s3, Response.readBytes, Response.writeEntries] using
      StepNoReserve.arrive (cfg := cfg) (s := s2) (pre := []) (post := [Response.read cap])
        (r := Response.read cap) rfl
  · simp [s3]
  · simp [s3]; omega

/-- Without reservation, two write responses overflow a one-entry B buffer on a write-only port. -/
theorem no_reserve_write_overflows :
    ∃ s1 s2 s3,
      StepNoReserve ⟨0, 0, 1, 1⟩ State.empty s1 ∧
      StepNoReserve ⟨0, 0, 1, 1⟩ s1 s2 ∧
      StepNoReserve ⟨0, 0, 1, 1⟩ s2 s3 ∧
      Response.write ∈ s3.pending ∧ 1 < s3.writeOccupied + 1 := by
  let cfg : Config := ⟨0, 0, 1, 1⟩
  let s1 : State := ⟨0, 0, 1, 0, [Response.write], []⟩
  let s2 : State := ⟨0, 0, 2, 0, [Response.write, Response.write], []⟩
  let s3 : State := ⟨0, 0, 1, 1, [Response.write], [Response.write]⟩
  refine ⟨s1, s2, s3, ?_, ?_, ?_, ?_, ?_⟩
  · simpa [cfg, s1, State.empty] using
      StepNoReserve.admitWrite (cfg := cfg) (s := State.empty) (Nat.le_refl 1)
  · simpa [cfg, s1, s2] using
      StepNoReserve.admitWrite (cfg := cfg) (s := s1) (Nat.le_refl 1)
  · simpa [cfg, s2, s3, Response.readBytes, Response.writeEntries] using
      StepNoReserve.arrive (cfg := cfg) (s := s2) (pre := []) (post := [Response.write])
        (r := Response.write) rfl
  · simp [s3]
  · simp [s3]

/-- Variant that releases reserved room while the request is still in flight
    (`r ∈ s.pending`), before its response arrives in the buffer. -/
inductive StepEarlyRelease (cfg : Config) : State → State → Prop where
  | compliant {s s' : State} : Step cfg s s' → StepEarlyRelease cfg s s'
  | releaseReserved {s : State} {r : Response} (hp : r ∈ s.pending) :
      StepEarlyRelease cfg s ⟨s.readReserved - r.readBytes, s.readOccupied,
                              s.writeReserved - r.writeEntries, s.writeOccupied,
                              s.pending, s.held⟩

/-- Releasing reserved room before the response arrives breaks `Inv`. -/
theorem not_inv_step_early_release :
    ¬ (∀ cfg s s', Inv cfg s → StepEarlyRelease cfg s s' → Inv cfg s') := by
  intro h
  let cfg : Config := ⟨0, 0, 1, 1⟩
  let s1 : State := ⟨0, 0, 1, 0, [Response.write], []⟩
  let s2 : State := ⟨0, 0, 0, 0, [Response.write], []⟩
  have hinv1 : Inv cfg s1 := by
    simp [Inv, cfg, s1, readSum, writeSum, Response.readBytes, Response.writeEntries]
  have hstep : StepEarlyRelease cfg s1 s2 := by
    simpa [cfg, s1, s2, Response.readBytes, Response.writeEntries] using
      StepEarlyRelease.releaseReserved (cfg := cfg) (s := s1) (r := Response.write) (by simp [s1])
  have hinv2 := h cfg s1 s2 hinv1 hstep
  obtain ⟨_, _, _, hwres, _, _⟩ := hinv2
  simp [s2, writeSum, Response.writeEntries] at hwres

/-- Releasing reserved read room before response arrival lets a second read take
    that room, so the second arriving response overflows read capacity. -/
theorem early_release_read_overflows {cap : Nat} (hpos : 0 < cap) :
    ∃ s1 s2 s3 s4,
      StepEarlyRelease ⟨cap, cap, 0, 0⟩ State.empty s1 ∧
      StepEarlyRelease ⟨cap, cap, 0, 0⟩ s1 s2 ∧
      StepEarlyRelease ⟨cap, cap, 0, 0⟩ s2 s3 ∧
      StepEarlyRelease ⟨cap, cap, 0, 0⟩ s3 s4 ∧
      Response.read cap ∈ s4.pending ∧ cap < s4.readOccupied + cap := by
  let cfg : Config := ⟨cap, cap, 0, 0⟩
  let s1 : State := ⟨cap, 0, 0, 0, [Response.read cap], []⟩
  let s2 : State := ⟨0, 0, 0, 0, [Response.read cap], []⟩
  let s3 : State := ⟨cap, 0, 0, 0, [Response.read cap, Response.read cap], []⟩
  let s4 : State := ⟨0, cap, 0, 0, [Response.read cap], [Response.read cap]⟩
  refine ⟨s1, s2, s3, s4, ?_, ?_, ?_, ?_, ?_, ?_⟩
  · refine StepEarlyRelease.compliant ?_
    have hroom : State.empty.readReserved + State.empty.readOccupied + cap ≤ cfg.readCap := by
      simp [cfg, State.empty]
    simpa [cfg, s1, State.empty] using
      Step.admitRead (cfg := cfg) (s := State.empty) hpos (Nat.le_refl cap) hroom
  · simpa [cfg, s1, s2, Response.readBytes, Response.writeEntries] using
      StepEarlyRelease.releaseReserved (cfg := cfg) (s := s1) (r := Response.read cap)
        (by simp [s1])
  · refine StepEarlyRelease.compliant ?_
    have hroom : s2.readReserved + s2.readOccupied + cap ≤ cfg.readCap := by simp [cfg, s2]
    simpa [cfg, s2, s3] using
      Step.admitRead (cfg := cfg) (s := s2) hpos (Nat.le_refl cap) hroom
  · refine StepEarlyRelease.compliant ?_
    simpa [cfg, s3, s4, Response.readBytes, Response.writeEntries] using
      Step.arrive (cfg := cfg) (s := s3) (pre := []) (post := [Response.read cap])
        (r := Response.read cap) rfl
  · simp [s4]
  · simp [s4]; omega

/-- Releasing a reserved write entry before response arrival lets a second write
    take that entry, overflowing a one-entry write buffer on arrival. -/
theorem early_release_write_overflows :
    ∃ s1 s2 s3 s4,
      StepEarlyRelease ⟨0, 0, 1, 1⟩ State.empty s1 ∧
      StepEarlyRelease ⟨0, 0, 1, 1⟩ s1 s2 ∧
      StepEarlyRelease ⟨0, 0, 1, 1⟩ s2 s3 ∧
      StepEarlyRelease ⟨0, 0, 1, 1⟩ s3 s4 ∧
      Response.write ∈ s4.pending ∧ 1 < s4.writeOccupied + 1 := by
  let cfg : Config := ⟨0, 0, 1, 1⟩
  let s1 : State := ⟨0, 0, 1, 0, [Response.write], []⟩
  let s2 : State := ⟨0, 0, 0, 0, [Response.write], []⟩
  let s3 : State := ⟨0, 0, 1, 0, [Response.write, Response.write], []⟩
  let s4 : State := ⟨0, 0, 0, 1, [Response.write], [Response.write]⟩
  refine ⟨s1, s2, s3, s4, ?_, ?_, ?_, ?_, ?_, ?_⟩
  · refine StepEarlyRelease.compliant ?_
    have hroom : State.empty.writeReserved + State.empty.writeOccupied + 1 ≤ cfg.writeCap := by
      simp [cfg, State.empty]
    simpa [cfg, s1, State.empty] using
      Step.admitWrite (cfg := cfg) (s := State.empty) (Nat.le_refl 1) hroom
  · simpa [cfg, s1, s2, Response.readBytes, Response.writeEntries] using
      StepEarlyRelease.releaseReserved (cfg := cfg) (s := s1) (r := Response.write)
        (by simp [s1])
  · refine StepEarlyRelease.compliant ?_
    have hroom : s2.writeReserved + s2.writeOccupied + 1 ≤ cfg.writeCap := by simp [cfg, s2]
    simpa [cfg, s2, s3] using
      Step.admitWrite (cfg := cfg) (s := s2) (Nat.le_refl 1) hroom
  · refine StepEarlyRelease.compliant ?_
    simpa [cfg, s3, s4, Response.readBytes, Response.writeEntries] using
      Step.arrive (cfg := cfg) (s := s3) (pre := []) (post := [Response.write])
        (r := Response.write) rfl
  · simp [s4]
  · simp [s4]

/-- When `readCap < minReadBytes`, a reserving buffer cannot admit a maximum-size
    read even when empty. -/
theorem small_capacity_blocks_max_read {cfg : Config} (hsmall : cfg.readCap < cfg.minReadBytes) :
    ¬ ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.read cfg.minReadBytes] := by
  rintro ⟨s', hstep, hpend⟩
  cases hstep with
  | @admitRead sz _ _ hroom =>
    simp [State.empty] at hroom hpend
    omega
  | admitWrite => simp [State.empty] at hpend
  | admitAtomic => simp [State.empty] at hpend
  | arrive hp => simp [State.empty] at hp
  | release hh => simp [State.empty] at hh
  | idle => simp [State.empty] at hpend

/-- When `writeCap < 1`, a reserving buffer cannot admit any write even when empty.
    In particular, a zero-capacity buffer on a write-only port cannot remove a B wait. -/
theorem small_capacity_blocks_write {cfg : Config} (hsmall : cfg.writeCap < 1) :
    ¬ ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.write] := by
  rintro ⟨s', hstep, hpend⟩
  cases hstep with
  | admitRead => simp [State.empty] at hpend
  | @admitWrite _ hroom =>
    simp [State.empty] at hroom
    omega
  | admitAtomic => simp [State.empty] at hpend
  | arrive hp => simp [State.empty] at hp
  | release hh => simp [State.empty] at hh
  | idle => simp [State.empty] at hpend

end ComponentBuffer
