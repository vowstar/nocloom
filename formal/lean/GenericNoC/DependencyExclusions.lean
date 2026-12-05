import GenericNoC.Wormhole

namespace DependencyExclusions

/-- X1 for a bound destination. Only one input slot can hold a word for it. -/
theorem bound_input_unique {c : Wormhole.Config} {s : Nat → Wormhole.St}
    (wf : Wormhole.WF c) (initial : s 0 = Wormhole.St.empty)
    (step : ∀ n, Wormhole.Step c (s n) (s (n + 1))) (n d p q : Nat)
    (bound : c.bound d = true) (left : Wormhole.touches c (s n) p d)
    (right : Wormhole.touches c (s n) q d) : p = q :=
  (Wormhole.inv_run wf initial step n).bound_one d p q bound left right

/-- X4, X5 and X6 when the outlet supplies a coherent stream. Once the grant
    points to one packet, an unrelated head cannot occupy that input before
    the packet releases it. `cross = false` is the outlet's coherence premise. -/
theorem coherent_read_cannot_switch {c : Wormhole.Config} {s : Nat → Wormhole.St}
    (wf : Wormhole.WF c) (initial : s 0 = Wormhole.St.empty)
    (step : ∀ n, Wormhole.Step c (s n) (s (n + 1))) (n : Nat) {o p d : Nat}
    (coherent : c.cross p = false) (held : (s n).grant o = some p)
    (head : Wormhole.headIs (s n) p d) : c.route p d = some o := by
  by_cases same : c.route p d = some o
  · exact same
  · have other := (Wormhole.hold_across_needs_cross (Wormhole.inv_run wf initial step n)
      held head same).1
    simp [coherent] at other

/-- Local waits can be composed using paths of the ranked graph, even when the
    graph has no Wormhole model table. The hardware-to-path premise is separate
    from the rank certificate. -/
theorem no_closed_wait_of_paths {t : EdgeTable} (ranked : t.checkRank = true)
    {waits : Nat → Nat → Prop} (covered : ∀ u v, waits u v → t.Path u v)
    {members : Nat → Prop} {first : Nat} (present : members first)
    (closed : ∀ v, members v → ∃ u, members u ∧ waits u v) : False := by
  have descends : ∀ n v, t.rankOf v = n → members v → False := by
    intro n
    induction n using Nat.strongRecOn with
    | _ n ih =>
      intro v rank hv
      obtain ⟨u, hu, blocking⟩ := closed v hv
      have lower := (covered u v blocking).rank_lt ranked
      rw [rank] at lower
      exact ih _ lower u rfl hu
  exact descends _ first rfl present

end DependencyExclusions
