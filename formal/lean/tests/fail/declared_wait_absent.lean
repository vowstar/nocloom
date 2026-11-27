-- Must not compile: a declared wait that is not an edge of the table, although its rank rises.
import GenericNoC.Import
def table : EdgeTable := ⟨3, [(0, 1)], EdgeTable.rankArr #[0, 1, 2]⟩
def declared : List (Nat × Nat) := [(0, 2)]
theorem declared_in_table : declared.all (· ∈ table.edges) = true := by decide +kernel
