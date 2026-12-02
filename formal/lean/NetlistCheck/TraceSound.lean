import NetlistCheck.Trace

/-!
# The cycle evaluator computes `Netlist.eval` and `Split.update`

`evalAll_eq`: the one-pass array of `Trace.evalAll` is `Netlist.eval` at every
index. `next_eq`: a register whose clock rises takes `Split.update` of
`Netlist.eval`. The evaluator therefore adds no reading of its own to the
combinational part or to a register update, only the choice of which
registers update (`clockRises`) and the asynchronous clears (`clear`).
-/

namespace NetlistCheck
namespace Trace
open Netlist

theorem evalStep_go (N : Netlist) (inp leaf : Nat → Nat) :
    ∀ (l : List Value) (acc : Array Nat),
      (∀ j (hj : j < acc.size), acc[j] = N.eval inp leaf j) →
      (∀ k (hk : k < l.length), N.values[acc.size + k]? = some l[k]) →
      (l.foldl (evalStep N inp leaf) acc).size = acc.size + l.length ∧
      ∀ j (hj : j < (l.foldl (evalStep N inp leaf) acc).size),
        (l.foldl (evalStep N inp leaf) acc)[j] = N.eval inp leaf j := by
  intro l
  induction l with
  | nil => intro acc hacc _; exact ⟨by simp, by simpa using hacc⟩
  | cons v l ih =>
    intro acc hacc hl
    have hv : N.values[acc.size]? = some v := by simpa using hl 0 (by simp)
    have hx : N.evalValue inp leaf (fun a => if h : a < acc.size then acc[a] else 0) acc.size v =
        N.eval inp leaf acc.size := by
      rw [Netlist.eval, hv]
      simp only
      congr 1
      funext a
      by_cases ha : a < acc.size
      · simp [ha, hacc a ha]
      · simp [ha]
    have hacc' : ∀ j (hj : j < (evalStep N inp leaf acc v).size),
        (evalStep N inp leaf acc v)[j] = N.eval inp leaf j := by
      intro j hj
      simp only [evalStep, Array.size_push] at hj
      simp only [evalStep]
      rw [Array.getElem_push]
      split
      · exact hacc j (by assumption)
      · have : j = acc.size := by omega
        subst this
        exact hx
    have hl' : ∀ k (hk : k < l.length),
        N.values[(evalStep N inp leaf acc v).size + k]? = some l[k] := by
      intro k hk
      have := hl (k + 1) (by simp; omega)
      simpa [evalStep, Nat.add_assoc, Nat.add_comm 1 k] using this
    obtain ⟨hs, he⟩ := ih (evalStep N inp leaf acc v) hacc' hl'
    refine ⟨?_, he⟩
    simp only [List.foldl_cons, List.length_cons]
    rw [hs]
    simp [evalStep]
    omega

theorem evalAll_size (N : Netlist) (inp leaf : Nat → Nat) :
    (evalAll N inp leaf).size = N.values.size := by
  have := (evalStep_go N inp leaf N.values.toList #[] (by simp) (by simp)).1
  simpa [evalAll, Array.foldl_toList] using this

/-- The one-pass array is `Netlist.eval` at every index, and 0 past the end
as `Netlist.eval` is. -/
theorem evalAll_eq (N : Netlist) (inp leaf : Nat → Nat) (i : Nat) :
    (evalAll N inp leaf)[i]?.getD 0 = N.eval inp leaf i := by
  by_cases hi : i < N.values.size
  · have h := (evalStep_go N inp leaf N.values.toList #[] (by simp) (by simp)).2
    have hs := evalAll_size N inp leaf
    have hi' : i < (evalAll N inp leaf).size := by omega
    rw [Array.getElem?_eq_getElem hi']
    simpa [evalAll, Array.foldl_toList] using h i (by simpa [evalAll, Array.foldl_toList] using hi')
  · have hs := evalAll_size N inp leaf
    rw [Array.getElem?_eq_none (by omega)]
    rw [Netlist.eval, Array.getElem?_eq_none (by omega)]
    rfl

theorem evalAll_fun (N : Netlist) (inp leaf : Nat → Nat) :
    at! (evalAll N inp leaf) = N.eval inp leaf := by
  funext i
  exact evalAll_eq N inp leaf i

/-- An edge on the netlist's own values is `Split.update` of `Netlist.eval`. -/
theorem next_eq (N : Netlist) (inp : Nat → Nat) (rise : Nat → Bool) (regs : Array Nat)
    {i : Nat} (hi : i < N.values.size) {s : State} (hs : stateAt N i = some s)
    (hr : clockRises N (N.eval inp (at! regs)) rise s.clock = true) :
    at! (next N (at! (evalAll N inp (at! regs))) rise regs) i =
      Split.update (N.eval inp (at! regs)) s := by
  rw [evalAll_fun]
  simp [at!, next, hi, hs, hr]

end Trace
end NetlistCheck
