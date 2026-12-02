-- Must not compile: without the capacity premise (`minReadBytes ≤ readCap` or
-- `minWriteResponses ≤ writeCap`), an empty reserving buffer cannot admit a
-- maximum-size read or a write.
import GenericNoC.ComponentBuffer
open ComponentBuffer

theorem can_admit_max_read_without_capacity {cfg : Config}
    {sz : Nat} (hpos : 0 < sz) (hsz : sz ≤ cfg.minReadBytes) :
    ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.read sz] := by
  refine ⟨⟨sz, 0, 0, 0, [Response.read sz], []⟩, ?_, rfl⟩
  have hroom : State.empty.readReserved + State.empty.readOccupied + sz ≤ cfg.readCap := by
    simp [State.empty]; omega
  simpa [State.empty] using Step.admitRead (cfg := cfg) (s := State.empty) hpos hsz hroom

theorem can_admit_write_without_capacity {cfg : Config} (hwr : 1 ≤ cfg.minWriteResponses) :
    ∃ s', Step cfg State.empty s' ∧ s'.pending = [Response.write] := by
  refine ⟨⟨0, 0, 1, 0, [Response.write], []⟩, ?_, rfl⟩
  have hroom : State.empty.writeReserved + State.empty.writeOccupied + 1 ≤ cfg.writeCap := by
    simp [State.empty]; omega
  simpa [State.empty] using Step.admitWrite (cfg := cfg) (s := State.empty) hwr hroom
