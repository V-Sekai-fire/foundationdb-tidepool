import TrustLean.MicroC.FuncEval
import Std.Tactic.BVDecide
/-!
# `popcount`, specified, proved and emitted as C through Trust-Lean MicroC

The kernel's array-mapped tries index by population count (no hashing: bit tests and `popcount`). MicroC already has
the bitwise ops; `popcount` is not a native op, so it is emulated as the standard SWAR sequence over `&`, `>>`, `-`,
`+` and proved: `popcnt` (the sequence, in Lean) is what the MicroC function computes (`rfl`), and `popcnt v` equals
the true number of set bits (`bv_decide`, for every 32-bit `v`). No native op, so the proved printer does not grow.
(`^` is already a MicroC op, `MicroCBinOp.bxor`, so it needs no emulation.)
-/
namespace GarrisonBits
open TrustLean

/-- The SWAR population count on `UInt32` (no multiply). -/
def popcnt (v : UInt32) : UInt32 :=
  let v := v - ((v >>> 1) &&& (0x55555555 : UInt32))
  let v := (v &&& (0x33333333 : UInt32)) + ((v >>> 2) &&& (0x33333333 : UInt32))
  let v := (v + (v >>> 4)) &&& (0x0f0f0f0f : UInt32)
  let v := v + (v >>> 8)
  let v := v + (v >>> 16)
  v &&& (0x3f : UInt32)

/-- The reference: the number of set bits of `v`, as a sum of its 32 bits. -/
def bitcount (v : UInt32) : UInt32 :=
    ((v >>> 0) &&& (1 : UInt32)) +
    ((v >>> 1) &&& (1 : UInt32)) +
    ((v >>> 2) &&& (1 : UInt32)) +
    ((v >>> 3) &&& (1 : UInt32)) +
    ((v >>> 4) &&& (1 : UInt32)) +
    ((v >>> 5) &&& (1 : UInt32)) +
    ((v >>> 6) &&& (1 : UInt32)) +
    ((v >>> 7) &&& (1 : UInt32)) +
    ((v >>> 8) &&& (1 : UInt32)) +
    ((v >>> 9) &&& (1 : UInt32)) +
    ((v >>> 10) &&& (1 : UInt32)) +
    ((v >>> 11) &&& (1 : UInt32)) +
    ((v >>> 12) &&& (1 : UInt32)) +
    ((v >>> 13) &&& (1 : UInt32)) +
    ((v >>> 14) &&& (1 : UInt32)) +
    ((v >>> 15) &&& (1 : UInt32)) +
    ((v >>> 16) &&& (1 : UInt32)) +
    ((v >>> 17) &&& (1 : UInt32)) +
    ((v >>> 18) &&& (1 : UInt32)) +
    ((v >>> 19) &&& (1 : UInt32)) +
    ((v >>> 20) &&& (1 : UInt32)) +
    ((v >>> 21) &&& (1 : UInt32)) +
    ((v >>> 22) &&& (1 : UInt32)) +
    ((v >>> 23) &&& (1 : UInt32)) +
    ((v >>> 24) &&& (1 : UInt32)) +
    ((v >>> 25) &&& (1 : UInt32)) +
    ((v >>> 26) &&& (1 : UInt32)) +
    ((v >>> 27) &&& (1 : UInt32)) +
    ((v >>> 28) &&& (1 : UInt32)) +
    ((v >>> 29) &&& (1 : UInt32)) +
    ((v >>> 30) &&& (1 : UInt32)) +
    ((v >>> 31) &&& (1 : UInt32))

/-- **The gate.** The SWAR sequence counts the set bits, for every 32-bit value. -/
theorem popcnt_is_bitcount (v : UInt32) : popcnt v = bitcount v := by
  simp only [popcnt, bitcount]
  bv_decide

private def seqs : List MicroCStmt → MicroCStmt
  | [] => .skip
  | [s] => s
  | s :: rest => .seq s (seqs rest)
private def v (x : String) : MicroCExpr := .varRef x
private def bin (op : MicroCBinOp) (l r : MicroCExpr) : MicroCExpr := .binOp op l r
private def k (n : UInt32) : MicroCExpr := .litU32 n

/-- The SWAR sequence as MicroC statements into `t`, from `src`. -/
private def popcntInto (t : String) (src : MicroCExpr) : List MicroCStmt :=
  [.assign t (bin .sub src (bin .band (bin .bshr src (k 1)) (k 0x55555555))),
   .assign t (bin .add (bin .band (v t) (k 0x33333333)) (bin .band (bin .bshr (v t) (k 2)) (k 0x33333333))),
   .assign t (bin .band (bin .add (v t) (bin .bshr (v t) (k 4))) (k 0x0f0f0f0f)),
   .assign t (bin .add (v t) (bin .bshr (v t) (k 8))),
   .assign t (bin .add (v t) (bin .bshr (v t) (k 16))),
   .assign t (bin .band (v t) (k 0x3f))]

def popcount : MicroCFunc where
  name := "popcount"
  ret := .u32
  params := [("x", .u32)]
  locals := [("t", .u32)]
  body := seqs (popcntInto "t" (v "x") ++ [.return_ (some (v "t"))])

theorem popcount_wf : WFFunc popcount := by decide
theorem popcount_roundtrip : parseMicroCFunc (microCFuncToString popcount) = some popcount :=
  master_func_roundtrip popcount popcount_wf

/-- The MicroC function computes `popcnt`, hence (with `popcnt_is_bitcount`) the true set-bit count. -/
theorem popcount_spec (x : UInt32) :
    evalFuncS32 64 popcount [.val (.w x)] = some (.w (popcnt x), []) := by rfl

end GarrisonBits
