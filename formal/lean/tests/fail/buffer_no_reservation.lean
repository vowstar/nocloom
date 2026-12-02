-- Must not compile: without the admission reservation premise (`StepNoReserve`),
-- `Inv` is not preserved across a step.
import GenericNoC.ComponentBuffer
open ComponentBuffer

theorem inv_step_no_reserve {cfg : Config} {s s' : State}
    (hinv : Inv cfg s) (hstep : StepNoReserve cfg s s') : Inv cfg s' := by
  obtain ⟨hrres, hrocc, hrcap, hwres, hwocc, hwcap⟩ := hinv
  cases hstep with
  | @admitRead sz _ _ =>
    refine ⟨?_, hrocc, ?_, ?_, hwocc, hwcap⟩
    · simp only [readSum_cons, Response.readBytes]; omega
    · dsimp only; omega
    · simp only [writeSum_cons, Response.writeEntries]; omega
  | admitWrite _ =>
    refine ⟨?_, hrocc, hrcap, ?_, hwocc, ?_⟩
    · simp only [readSum_cons, Response.readBytes]; omega
    · simp only [writeSum_cons, Response.writeEntries]; omega
    · dsimp only; omega
  | arrive hp =>
    exact inv_step ⟨hrres, hrocc, hrcap, hwres, hwocc, hwcap⟩ (Step.arrive hp)
