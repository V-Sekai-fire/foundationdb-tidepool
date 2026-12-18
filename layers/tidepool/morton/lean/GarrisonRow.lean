import TrustLean.MicroC.FuncEval
import Std.Tactic.BVDecide
/-!
# The FDB-row decode kernels for the multi-process ghost path, proved and emitted as C (Trust-Lean MicroC)

In the process-scaled layer (tick-inventory #30) a process reads the union world back from FoundationDB: a stream
of 40-byte rows `id(4) | write-tick(4) | Row(32)`, the `Row`'s `x,y` floats at byte 8 and 12, its `state` byte at
byte 17. Read as ten little-endian `uint32` words a row, `state` is byte 1 of word 4, and "the newer copy wins"
(the same rule the audit checks, world.cpp) is an unsigned compare of two write-ticks. Both are integer, so both
go through MicroC; the positions are floats, which MicroC has no type for, so the C++ reinterprets those words.
-/

namespace GarrisonRow
open TrustLean

/-- The state byte: byte 1 of word 4 (`Row` byte 17 = layer(16), state(17)). -/
def rowState (w : UInt32) : UInt32 := (w >>> 8) &&& (0xff : UInt32)

/-- The reference: bits 8..15 of `w`, weighted. -/
def rowStateRef (w : UInt32) : UInt32 :=
  ((w >>> 8) &&& (1 : UInt32)) * (1 : UInt32) + ((w >>> 9) &&& (1 : UInt32)) * (2 : UInt32) +
  ((w >>> 10) &&& (1 : UInt32)) * (4 : UInt32) + ((w >>> 11) &&& (1 : UInt32)) * (8 : UInt32) +
  ((w >>> 12) &&& (1 : UInt32)) * (16 : UInt32) + ((w >>> 13) &&& (1 : UInt32)) * (32 : UInt32) +
  ((w >>> 14) &&& (1 : UInt32)) * (64 : UInt32) + ((w >>> 15) &&& (1 : UInt32)) * (128 : UInt32)

/-- **Gate.** The shift-and-mask reads exactly the eight bits of byte 1, for every word. -/
theorem rowState_is_byte1 (w : UInt32) : rowState w = rowStateRef w := by
  simp only [rowState, rowStateRef]; bv_decide

/-- The newest-copy rule: `1` when write-tick `a` is at least `b` (unsigned), else `0`. Ties keep `a`. -/
def rowNewer (a b : UInt32) : UInt32 := if a < b then (0 : UInt32) else (1 : UInt32)

/-- **Gate.** `rowNewer` is exactly the unsigned `a ≥ b` predicate as `1`/`0`. -/
theorem rowNewer_is_ge (a b : UInt32) : rowNewer a b = (if b ≤ a then (1 : UInt32) else 0) := by
  simp only [rowNewer]; bv_decide

private def v (x : String) : MicroCExpr := .varRef x
private def bin (op : MicroCBinOp) (l r : MicroCExpr) : MicroCExpr := .binOp op l r
private def k (n : UInt32) : MicroCExpr := .litU32 n

def row_state : MicroCFunc where
  name := "row_state"
  ret := .u32
  params := [("w", .u32)]
  locals := []
  body := .return_ (some (bin .band (bin .bshr (v "w") (k 8)) (k 0xff)))

def row_newer : MicroCFunc where
  name := "row_newer"
  ret := .u32
  params := [("a", .u32), ("b", .u32)]
  locals := []
  body := .ite (bin .ltOp (v "a") (v "b")) (.return_ (some (k 0))) (.return_ (some (k 1)))

theorem row_state_wf : WFFunc row_state := by decide
theorem row_newer_wf : WFFunc row_newer := by decide
theorem row_state_roundtrip : parseMicroCFunc (microCFuncToString row_state) = some row_state :=
  master_func_roundtrip row_state row_state_wf
theorem row_newer_roundtrip : parseMicroCFunc (microCFuncToString row_newer) = some row_newer :=
  master_func_roundtrip row_newer row_newer_wf

/-- The emitted `row_state` computes `rowState` (hence byte 1), for every word. -/
theorem row_state_spec (w : UInt32) : evalFuncS32 64 row_state [.val (.w w)] = some (.w (rowState w), []) := by rfl

def funcs : List MicroCFunc := [row_state, row_newer]

end GarrisonRow
