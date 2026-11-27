namespace GenericNoC.QueueComposition

/-- One accepted input and one accepted output at most. The words already
    stored come before the new input, and any output leaves from the head. -/
def Edge (size : Nat) (before after : List α) (input output : Option α) : Prop :=
  before.length ≤ size ∧ after.length ≤ size ∧
    before ++ input.toList = output.toList ++ after

/-- A chain records the shared transfer at each connection. Its contents
    list words in delivery order, downstream storage before upstream storage. -/
inductive Chain (α : Type) : Nat → List α → List α → Option α → Option α → Prop where
  | direct (word : Option α) : Chain α 0 [] [] word word
  | connect {up down : Nat} {q q' r r' : List α} {i wire o : Option α} :
      Edge up q q' i wire → Chain α down r r' wire o →
        Chain α (up + down) (r ++ q) (r' ++ q') i o

theorem Chain.sound {size : Nat} {before after : List α} {input output : Option α}
    (h : Chain α size before after input output) : Edge size before after input output := by
  induction h with
  | direct word => simp [Edge]
  | @connect up down q q' r r' i wire o head _ rest =>
    obtain ⟨hq, hq', head⟩ := head
    obtain ⟨hr, hr', rest⟩ := rest
    simp only [Edge, List.length_append]
    refine ⟨by omega, by omega, ?_⟩
    calc
      (r ++ q) ++ i.toList = r ++ (q ++ i.toList) := List.append_assoc _ _ _
      _ = (r ++ wire.toList) ++ q' := by rw [head, List.append_assoc]
      _ = o.toList ++ (r' ++ q') := by rw [rest, List.append_assoc]

end GenericNoC.QueueComposition
