module

import Std.Data.HashSet
import all Init.ShareCommon

/-!
`ShareCommon` must hash all bits of big numbers. When it hashed only their low 32 bits, sharing many
distinct big numbers that agree in those bits took quadratic time.
-/

/-- The number of distinct `ShareCommon` hashes of the big numbers `xs`. -/
unsafe def numHashes (xs : List Nat) : Nat :=
  (Std.HashSet.ofList (xs.map fun x => ShareCommon.Internal.Object.hash (unsafeCast x))).size

-- The low 64 bits of `(i + 1) <<< 64` are zero, and so are those of `65536 ^ i` for `i ≥ 4`.
/-- info: 4000 -/
#guard_msgs in
#eval numHashes ((List.range 4000).map fun i => (i + 1) <<< 64)

/-- info: 4000 -/
#guard_msgs in
#eval numHashes ((List.range 4000).map fun i => 65536 ^ (i + 4))
