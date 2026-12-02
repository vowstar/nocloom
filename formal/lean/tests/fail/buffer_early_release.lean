-- Must not compile: releasing reserved room before the response arrives
-- (`StepEarlyRelease`) does not preserve `Inv`.
import GenericNoC.ComponentBuffer
open ComponentBuffer

theorem inv_step_early_release {cfg : Config} {s s' : State}
    (hinv : Inv cfg s) (hstep : StepEarlyRelease cfg s s') : Inv cfg s' := by
  cases hstep with
  | compliant h => exact inv_step hinv h
  | @releaseReserved r _ =>
    obtain ⟨hrres, hrocc, hrcap, hwres, hwocc, hwcap⟩ := hinv
    refine ⟨?_, hrocc, ?_, ?_, hwocc, ?_⟩
    · dsimp only; omega
    · dsimp only; omega
    · dsimp only; omega
    · dsimp only; omega
