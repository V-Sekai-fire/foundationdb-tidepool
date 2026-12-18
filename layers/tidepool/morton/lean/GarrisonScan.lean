import TrustLean.MicroC.FuncEval

/-!
# The phased view scan of one run of players (tools/aoi step 3), specified, proved and emitted as C

`build_view` takes runs of Morton-sorted players from the radix tree's AABB query. For each player `k` of a run
this kernel decides, from fixed-point positions (1/64 unit, `uint32_t`), whether the viewer reads it this tick:
it keeps a player within 155 units that is near (within 50) or due (its phase this tick), and drops the rest of
the ring, which the C++ carries until due (entering and leaving may take up to 4 ticks, docs/CORE.md). An
accepted player is written to `out` as `k` with bit 31 set when near and bit 30 set when within 150 (enter).

Fixed point: a coordinate rounds to the nearest 1/64, so a quantized distance is within 0.0111 of the true one.
The thresholds lean safe: keep at 155 (true at most 155.012, under the checks' 155.5), near at 50 + 2/64 (no
player truly within 50 is read as far), enter at 150 + 1/64. Each axis is rejected beyond 155 before squaring,
so `dx² + dy² ≤ 2 · 9920² < 2^32`.
-/

namespace GarrisonScan
open TrustLean

def KQ : UInt32 := 9920              -- 155 · 64: an axis farther than this cannot be kept
def KEEP2 : UInt32 := 98406400       -- 9920²
def NEAR2 : UInt32 := 10252804       -- (50 · 64 + 2)²
def AOI2 : UInt32 := 92179201        -- (150 · 64 + 1)²
def NEARBIT : UInt32 := 0x80000000
def ENTERBIT : UInt32 := 0x40000000

/-! ## The specification -/

def absDiff (a b : UInt32) : UInt32 := if a < b then b - a else a - b

/-- The decision for one player: `some` the word written to `out`, or `none` when not read this tick. -/
def decide1 (vx vy k px py due : UInt32) : Option UInt32 :=
  let dx := absDiff vx px
  let dy := absDiff vy py
  if KQ < dx ∨ KQ < dy then none
  else
    let d2 := dx * dx + dy * dy
    if KEEP2 < d2 then none
    else if NEAR2 < d2 ∧ due ≠ 1 then none
    else some (k ||| (if NEAR2 < d2 then 0 else NEARBIT) ||| (if AOI2 < d2 then 0 else ENTERBIT))

/-- The run `[a, b)`: the words written, in order. -/
def scanSpec (vx vy : UInt32) (a b : Nat) (qx qy due : List UInt32) : List UInt32 :=
  (List.range' a (b - a)).filterMap fun k =>
    decide1 vx vy (UInt32.ofNat k) (qx.getD k 0) (qy.getD k 0) (due.getD k 0)

/-! ## What the specification guarantees -/

private theorem near_le_keep (d : UInt32) (h : ¬ NEAR2 < d) : ¬ KEEP2 < d := by
  have hc : NEAR2.toNat < KEEP2.toNat := by decide
  rw [UInt32.lt_iff_toNat_lt] at *
  omega

/-- Nothing is read farther than 155 (quantized): each axis within `KQ` and the squared distance within
    `KEEP2`. -/
theorem decide1_kept (vx vy k px py due w : UInt32) (h : decide1 vx vy k px py due = some w) :
    ¬ KQ < absDiff vx px ∧ ¬ KQ < absDiff vy py ∧
      ¬ KEEP2 < absDiff vx px * absDiff vx px + absDiff vy py * absDiff vy py := by
  unfold decide1 at h
  dsimp only at h
  generalize absDiff vx px = dx at *
  generalize absDiff vy py = dy at *
  generalize dx * dx + dy * dy = d2 at *
  split_ifs at h with h1 h2 h3 <;> simp_all

/-- A near player (within 50 + 2/64, quantized) is always read, due or not, with the near bit set. -/
theorem decide1_near (vx vy k px py due : UInt32) (hx : ¬ KQ < absDiff vx px) (hy : ¬ KQ < absDiff vy py)
    (hn : ¬ NEAR2 < absDiff vx px * absDiff vx px + absDiff vy py * absDiff vy py) :
    decide1 vx vy k px py due = some (k ||| NEARBIT ||| (if AOI2 < absDiff vx px * absDiff vx px +
      absDiff vy py * absDiff vy py then 0 else ENTERBIT)) := by
  unfold decide1
  dsimp only
  generalize absDiff vx px = dx at *
  generalize absDiff vy py = dy at *
  generalize dx * dx + dy * dy = d2 at *
  have hk := near_le_keep d2 hn
  simp [hx, hy, hk, hn]

/-- A ring player (beyond 50 + 2/64, quantized) that is not due is not read: the caller carries it. -/
theorem decide1_ring_not_due (vx vy k px py due : UInt32)
    (hr : NEAR2 < absDiff vx px * absDiff vx px + absDiff vy py * absDiff vy py) (hd : due ≠ 1) :
    decide1 vx vy k px py due = none := by
  unfold decide1
  dsimp only
  generalize absDiff vx px = dx at *
  generalize absDiff vy py = dy at *
  generalize dx * dx + dy * dy = d2 at *
  split_ifs <;> simp_all

/-! ## The C: `scan_run` -/

private def v (x : String) : MicroCExpr := .varRef x
private def bin (op : MicroCBinOp) (l r : MicroCExpr) : MicroCExpr := .binOp op l r
private def k (n : UInt32) : MicroCExpr := .litU32 n
private def le (a b : MicroCExpr) : MicroCExpr := .unaryOp .lnot (bin .ltOp b a)

def seqs : List MicroCStmt → MicroCStmt
  | [] => .skip
  | [s] => s
  | s :: rest => .seq s (seqs rest)

/-- `t = (u < w) ? w - u : u - w;` -/
def absInto (t : String) (u w : String) : MicroCStmt :=
  .ite (bin .ltOp (v u) (v w)) (.assign t (bin .sub (v w) (v u))) (.assign t (bin .sub (v u) (v w)))

def scanRun : MicroCFunc where
  name := "scan_run"
  ret := .u32
  params := [("vx", .u32), ("vy", .u32), ("a", .u32), ("b", .u32), ("qx", .ptrU32), ("qy", .ptrU32),
    ("due", .ptrU32), ("out", .ptrU32), ("n", .u32)]
  locals := [("i", .u32), ("m", .u32), ("px", .u32), ("py", .u32), ("dx", .u32), ("dy", .u32),
    ("d2", .u32), ("f", .u32), ("c", .u32)]
  body := seqs [
    .assign "m" (v "n"),
    .assign "i" (v "a"),
    .while_ (bin .ltOp (v "i") (v "b")) (seqs [
      .load "px" (v "qx") (v "i"),
      .load "py" (v "qy") (v "i"),
      absInto "dx" "vx" "px",
      absInto "dy" "vy" "py",
      .ite (bin .land (le (v "dx") (k 9920)) (le (v "dy") (k 9920)))
        (seqs [
          .assign "d2" (bin .add (bin .mul (v "dx") (v "dx")) (bin .mul (v "dy") (v "dy"))),
          .ite (le (v "d2") (k 98406400))
            (seqs [
              .load "f" (v "due") (v "i"),
              .ite (bin .lor (le (v "d2") (k 10252804)) (bin .eqOp (v "f") (k 1)))
                (seqs [
                  .assign "c" (v "i"),
                  .ite (le (v "d2") (k 10252804)) (.assign "c" (bin .bor (v "c") (k 0x80000000))) .skip,
                  .ite (le (v "d2") (k 92179201)) (.assign "c" (bin .bor (v "c") (k 0x40000000))) .skip,
                  .store (v "out") (v "m") (v "c"),
                  .assign "m" (bin .add (v "m") (k 1))])
                .skip])
            .skip])
        .skip,
      .assign "i" (bin .add (v "i") (k 1))]),
    .return_ (some (v "m"))]

/-- The same scan in two passes, for SIMD: the first pass is straight-line per candidate (only assignments and
if-assignments, which a C compiler turns into vector blends) and writes one word a candidate to `tmp`, all ones when
the player is not read; the second pass compacts them into `out`. Every candidate's word is stored at `out[m]` and
`m` advances only for a kept one, so `out` needs room for `n + (b - a)` words, and `tmp` for `b - a`. A kept word is
never all ones while `b < 2^30` (the index sits below bit 30). -/
def scanRun2 : MicroCFunc where
  name := "scan_run2"
  ret := .u32
  params := [("vx", .u32), ("vy", .u32), ("a", .u32), ("b", .u32), ("qx", .ptrU32), ("qy", .ptrU32),
    ("due", .ptrU32), ("out", .ptrU32), ("n", .u32), ("tmp", .ptrU32)]
  locals := [("i", .u32), ("j", .u32), ("m", .u32), ("px", .u32), ("py", .u32), ("dx", .u32), ("dy", .u32),
    ("d2", .u32), ("f", .u32), ("w", .u32), ("len", .u32)]
  body := seqs [
    .assign "i" (v "a"),
    .while_ (bin .ltOp (v "i") (v "b")) (seqs [
      .load "px" (v "qx") (v "i"),
      .load "py" (v "qy") (v "i"),
      absInto "dx" "vx" "px",
      absInto "dy" "vy" "py",
      .assign "d2" (bin .add (bin .mul (v "dx") (v "dx")) (bin .mul (v "dy") (v "dy"))),
      .load "f" (v "due") (v "i"),
      .assign "w" (k 0xFFFFFFFF),
      .ite (bin .land (bin .land (le (v "dx") (k 9920)) (le (v "dy") (k 9920)))
          (bin .land (le (v "d2") (k 98406400)) (bin .lor (le (v "d2") (k 10252804)) (bin .eqOp (v "f") (k 1)))))
        (.assign "w" (v "i")) .skip,
      .ite (le (v "d2") (k 10252804)) (.assign "w" (bin .bor (v "w") (k 0x80000000))) .skip,
      .ite (le (v "d2") (k 92179201)) (.assign "w" (bin .bor (v "w") (k 0x40000000))) .skip,
      .store (v "tmp") (bin .sub (v "i") (v "a")) (v "w"),
      .assign "i" (bin .add (v "i") (k 1))]),
    .assign "m" (v "n"),
    .assign "j" (k 0),
    .assign "len" (bin .sub (v "b") (v "a")),
    .while_ (bin .ltOp (v "j") (v "len")) (seqs [
      .load "w" (v "tmp") (v "j"),
      .store (v "out") (v "m") (v "w"),
      .ite (.unaryOp .lnot (bin .eqOp (v "w") (k 0xFFFFFFFF))) (.assign "m" (bin .add (v "m") (k 1))) .skip,
      .assign "j" (bin .add (v "j") (k 1))]),
    .return_ (some (v "m"))]

theorem scanRun2_wf : WFFunc scanRun2 := by decide

theorem scanRun2_roundtrip : parseMicroCFunc (microCFuncToString scanRun2) = some scanRun2 :=
  master_func_roundtrip scanRun2 scanRun2_wf

theorem scanRun_wf : WFFunc scanRun := by decide

theorem scanRun_roundtrip : parseMicroCFunc (microCFuncToString scanRun) = some scanRun :=
  master_func_roundtrip scanRun scanRun_wf

end GarrisonScan
