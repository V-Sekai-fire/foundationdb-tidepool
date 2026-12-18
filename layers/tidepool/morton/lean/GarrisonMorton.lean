import TrustLean.MicroC.FuncEval
import Std.Tactic.BVDecide

/-!
# Garrison's 2D Morton code, specified, proved and emitted as C through Trust-Lean

A cell `(x, y)` of the server's grid (world.cpp, 25-unit cells, 400 a side) has the Morton code with `x` in the
even bits and `y` in the odd. Sorted by it, a quadtree cell (an aligned square of side `2^s`) is one run of
codes: the 2D form of contract-spatial-oracle's `morton_prefix_is_the_octree_cell` and hidama-fdb's
`code_in_prefix`, here proved for every 16-bit coordinate by `bv_decide`, not on a sample.

The C the server compiles is the three `MicroCFunc`s below, printed by Trust-Lean's proved printer
(`emitFile`); `evalFunc_u32_correct` makes what each computes on `Value` what it computes on `UInt32`, and the
`_spec` theorems make that the specification.
-/

namespace GarrisonMorton
open TrustLean

/-! ## The specification on `UInt32` -/

/-- The low 16 bits of `v` moved to the even bits. -/
def spread (v : UInt32) : UInt32 :=
  let t := v &&& 0xffff
  let t := (t ||| (t <<< 8)) &&& 0x00ff00ff
  let t := (t ||| (t <<< 4)) &&& 0x0f0f0f0f
  let t := (t ||| (t <<< 2)) &&& 0x33333333
  (t ||| (t <<< 1)) &&& 0x55555555

/-- The even bits of `v`, packed into the low 16. -/
def gather (v : UInt32) : UInt32 :=
  let t := v &&& 0x55555555
  let t := (t ||| (t >>> 1)) &&& 0x33333333
  let t := (t ||| (t >>> 2)) &&& 0x0f0f0f0f
  let t := (t ||| (t >>> 4)) &&& 0x00ff00ff
  (t ||| (t >>> 8)) &&& 0x0000ffff

def morton (x y : UInt32) : UInt32 := spread x ||| (spread y <<< 1)

/-! ## The gates, for every 16-bit coordinate -/

/-- Bit `i` of `x` is bit `2i` of the code, bit `i` of `y` is bit `2i + 1`. -/
theorem morton_bits (x y i : UInt32) (hi : i < 16) :
    (morton x y >>> (2 * i)) &&& 1 = (x >>> i) &&& 1 ∧
      (morton x y >>> (2 * i + 1)) &&& 1 = (y >>> i) &&& 1 := by
  simp only [morton, spread]
  bv_decide

/-- The inverse: `gather` reads `x` back from the code, and `y` from the code shifted by one. -/
theorem morton_roundtrip (x y : UInt32) (hx : x < 65536) (hy : y < 65536) :
    gather (morton x y) = x ∧ gather (morton x y >>> 1) = y := by
  simp only [morton, spread, gather]
  bv_decide

/-- Distinct cells have distinct codes. -/
theorem morton_injective (x y x' y' : UInt32) (hx : x < 65536) (hy : y < 65536) (hx' : x' < 65536)
    (hy' : y' < 65536) (h : morton x y = morton x' y') : x = x' ∧ y = y' := by
  have a := morton_roundtrip x y hx hy
  have b := morton_roundtrip x' y' hx' hy'
  rw [h] at a
  exact ⟨a.1.symm.trans b.1, a.2.symm.trans b.2⟩

/-- **The gate.** The prefix of a code above bit `2s` is its quadtree cell of side `2^s`: every cell of that
    square has the code of the square's origin in its top bits, so the square is one run of codes. (`s < 16`:
    at 16 the shift would be by 32, which a `uint32_t` cannot take; the whole grid is then the one cell.) -/
theorem morton_prefix_is_the_quadtree_cell (x y s : UInt32) (hs : s < 16) :
    morton x y >>> (2 * s) = morton ((x >>> s) <<< s) ((y >>> s) <<< s) >>> (2 * s) := by
  simp only [morton, spread]
  bv_decide

/-! ## The C: Trust-Lean MicroC functions -/

private def v (x : String) : MicroCExpr := .varRef x
private def bin (op : MicroCBinOp) (l r : MicroCExpr) : MicroCExpr := .binOp op l r
private def k (n : UInt32) : MicroCExpr := .litU32 n

/-- Statements in order, nested to the right as `bodyTy` requires (a `seq`'s first part is never a `seq`). -/
def seqs : List MicroCStmt → MicroCStmt
  | [] => .skip
  | [s] => s
  | s :: rest => .seq s (seqs rest)

/-- `t = src & 0xffffu; t = (t | (t << 8u)) & 0x00ff00ffu; … t = (t | (t << 1u)) & 0x55555555u;` -/
def spreadInto (t : String) (src : MicroCExpr) : List MicroCStmt :=
  [.assign t (bin .band src (k 0xffff)),
   .assign t (bin .band (bin .bor (v t) (bin .bshl (v t) (k 8))) (k 0x00ff00ff)),
   .assign t (bin .band (bin .bor (v t) (bin .bshl (v t) (k 4))) (k 0x0f0f0f0f)),
   .assign t (bin .band (bin .bor (v t) (bin .bshl (v t) (k 2))) (k 0x33333333)),
   .assign t (bin .band (bin .bor (v t) (bin .bshl (v t) (k 1))) (k 0x55555555))]

/-- `t = src & 0x55555555u; t = (t | (t >> 1u)) & 0x33333333u; … t = (t | (t >> 8u)) & 0x0000ffffu;` -/
def gatherInto (t : String) (src : MicroCExpr) : List MicroCStmt :=
  [.assign t (bin .band src (k 0x55555555)),
   .assign t (bin .band (bin .bor (v t) (bin .bshr (v t) (k 1))) (k 0x33333333)),
   .assign t (bin .band (bin .bor (v t) (bin .bshr (v t) (k 2))) (k 0x0f0f0f0f)),
   .assign t (bin .band (bin .bor (v t) (bin .bshr (v t) (k 4))) (k 0x00ff00ff)),
   .assign t (bin .band (bin .bor (v t) (bin .bshr (v t) (k 8))) (k 0x0000ffff))]

def morton2d : MicroCFunc where
  name := "morton2d"
  ret := .u32
  params := [("x", .u32), ("y", .u32)]
  locals := [("a", .u32), ("b", .u32)]
  body := seqs (spreadInto "a" (v "x") ++ spreadInto "b" (v "y") ++
    [.return_ (some (bin .bor (v "a") (bin .bshl (v "b") (k 1))))])

def morton2dX : MicroCFunc where
  name := "morton2d_x"
  ret := .u32
  params := [("m", .u32)]
  locals := [("t", .u32)]
  body := seqs (gatherInto "t" (v "m") ++ [.return_ (some (v "t"))])

def morton2dY : MicroCFunc where
  name := "morton2d_y"
  ret := .u32
  params := [("m", .u32)]
  locals := [("t", .u32)]
  body := seqs (gatherInto "t" (bin .bshr (v "m") (k 1)) ++ [.return_ (some (v "t"))])

def funcs : List MicroCFunc := [morton2d, morton2dX, morton2dY]

theorem morton2d_wf : WFFunc morton2d := by decide
theorem morton2dX_wf : WFFunc morton2dX := by decide
theorem morton2dY_wf : WFFunc morton2dY := by decide
theorem funcs_wf : WFFile funcs := by decide

theorem morton2d_roundtrip : parseMicroCFunc (microCFuncToString morton2d) = some morton2d :=
  master_func_roundtrip morton2d morton2d_wf
theorem morton2dX_roundtrip : parseMicroCFunc (microCFuncToString morton2dX) = some morton2dX :=
  master_func_roundtrip morton2dX morton2dX_wf
theorem morton2dY_roundtrip : parseMicroCFunc (microCFuncToString morton2dY) = some morton2dY :=
  master_func_roundtrip morton2dY morton2dY_wf


/-! ## The C computes the specification

`evalFuncS32` is Trust-Lean's `UInt32` evaluator of a function; the kernel runs it over each body for symbolic
arguments (`rfl`). `evalFunc_u32_correct` carries it to the `Value` evaluator the printed C is proved against. -/

theorem morton2d_spec (x y : UInt32) :
    evalFuncS32 64 morton2d [.val (.w x), .val (.w y)] = some (.w (morton x y), []) := by rfl

theorem morton2dX_spec (m : UInt32) :
    evalFuncS32 64 morton2dX [.val (.w m)] = some (.w (gather m), []) := by rfl

theorem morton2dY_spec (m : UInt32) :
    evalFuncS32 64 morton2dY [.val (.w m)] = some (.w (gather (m >>> 1)), []) := by rfl

theorem morton2d_value (x y : UInt32) :
    evalFunc_u32 64 morton2d [.val (.w x), .val (.w y)] = some (liftCall (.w (morton x y), [])) := by
  rw [evalFunc_u32_correct 64 morton2d _ morton2d_wf, morton2d_spec]; rfl

/-- The C decodes what it encodes, for every 16-bit cell: `morton2d_x (morton2d x y) = x` and
    `morton2d_y (morton2d x y) = y`, by the specs and `morton_roundtrip`. -/
theorem c_roundtrip (x y : UInt32) (hx : x < 65536) (hy : y < 65536) :
    evalFuncS32 64 morton2dX [.val (.w (morton x y))] = some (.w x, []) ∧
      evalFuncS32 64 morton2dY [.val (.w (morton x y))] = some (.w y, []) := by
  rw [morton2dX_spec, morton2dY_spec, (morton_roundtrip x y hx hy).1, (morton_roundtrip x y hx hy).2]
  exact ⟨rfl, rfl⟩

/-- Planted: the spec with `y` not shifted is not what the C computes (the check above can fail). -/
example : ¬ ∀ x y : UInt32,
    evalFuncS32 64 morton2d [.val (.w x), .val (.w y)] = some (.w (spread x ||| spread y), []) :=
  fun h => absurd (h 0 1) (by decide)

end GarrisonMorton
