-- Must not compile: a declared wait whose rank does not rise is not ranked.
import GenericNoC.Import
def table : EdgeTable := ⟨3, [(0, 1)], EdgeTable.rankArr #[0, 1, 1]⟩
def declared : List (Nat × Nat) := [(1, 2)]
theorem declared_ranked : declared.all table.edgeOk = true := by decide +kernel
