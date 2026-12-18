import GarrisonScan

/-! Seeded runs for `scan_run`: Trust-Lean's evaluator of the C (`evalFunc_u32`) must equal `scanSpec` on each;
then each run and its expected words are written for tools/scan/scan_run_test.c, which runs the emitted C.

    lake env lean --run ScanVectors.lean <out-file> -/

open TrustLean GarrisonScan

structure Rng where
  s : UInt64

def Rng.next (g : Rng) (n : Nat) : Nat × Rng :=
  let s := g.s * 6364136223846793005 + 1442695040888963407
  ((s >>> 33).toNat % n, ⟨s⟩)

/-- A viewer and a run of `len` players: coordinates within `spread` (in 1/64 units) of the viewer, clamped to the
    world, due at random; `n0` words already written. -/
def run1 (g : Rng) : (UInt32 × UInt32 × Nat × Nat × List UInt32 × List UInt32 × List UInt32 × Nat) × Rng := Id.run do
  let (vx, g) := g.next 640001
  let (vy, g) := g.next 640001
  let (si, g) := g.next 4
  let spread := [3200, 10240, 20000, 640000][si]!
  let (len, g) := g.next 120
  let (a, g) := g.next 40
  let (n0, g) := g.next 5
  let mut g := g
  let mut qx : List UInt32 := []
  let mut qy : List UInt32 := []
  let mut due : List UInt32 := []
  for _ in [0:a + len] do
    let (ox, g1) := g.next (2 * spread + 1)
    let (oy, g2) := g1.next (2 * spread + 1)
    let (d, g3) := g2.next 4
    g := g3
    qx := qx ++ [UInt32.ofNat (min 640000 (vx + ox - min (vx + ox) spread))]
    qy := qy ++ [UInt32.ofNat (min 640000 (vy + oy - min (vy + oy) spread))]
    due := due ++ [if d == 0 then 1 else 0]
  ((UInt32.ofNat vx, UInt32.ofNat vy, a, a + len, qx, qy, due, n0), g)

def w (n : UInt32) : Arg32 := .val (.w n)

def main (args : List String) : IO UInt32 := do
  let out := args.headD "scan_vectors.txt"
  let mut g : Rng := ⟨20261213⟩
  let mut lines : Array String := #[]
  let mut bad := 0
  let mut bad2 := 0
  let mut words := 0
  for _ in [0:400] do
    let ((vx, vy, a, b, qx, qy, due, n0), g') := run1 g
    g := g'
    let outBuf := List.replicate (n0 + (b - a)) (0 : UInt32)
    let spec := scanSpec vx vy a b qx qy due
    let r := evalFunc_u32 100000 scanRun
      [w vx, w vy, w (UInt32.ofNat a), w (UInt32.ofNat b), .buf qx, .buf qy, .buf due, .buf outBuf, w (UInt32.ofNat n0)]
    let expected := n0 + spec.length
    match r with
    | some (.int m, [_, _, _, ob]) =>
      let got := (ob.drop n0).take spec.length |>.map fun | .int z => UInt32.ofNat z.toNat | _ => 0
      if m.toNat != expected || got != spec then bad := bad + 1
    | _ => bad := bad + 1
    -- scan_run2: the same words, through its scratch buffer
    let r2 := evalFunc_u32 100000 scanRun2
      [w vx, w vy, w (UInt32.ofNat a), w (UInt32.ofNat b), .buf qx, .buf qy, .buf due, .buf outBuf, w (UInt32.ofNat n0),
        .buf (List.replicate (b - a) 0)]
    match r2 with
    | some (.int m, bufs) =>
      match bufs[3]? with
      | some ob =>
        let got := (ob.drop n0).take spec.length |>.map fun | .int z => UInt32.ofNat z.toNat | _ => 0
        if m.toNat != expected || got != spec then bad2 := bad2 + 1
      | none => bad2 := bad2 + 1
    | _ => bad2 := bad2 + 1
    words := words + spec.length
    let nums (l : List UInt32) := " ".intercalate (l.map (toString ·.toNat))
    lines := lines.push s!"{vx} {vy} {a} {b} {n0} {qx.length} {nums qx} {nums qy} {nums due} {spec.length} {nums spec}"
  IO.FS.writeFile out ("\n".intercalate lines.toList ++ "\n")
  IO.println s!"{lines.size} runs, {words} words: Trust-Lean's evaluator of scan_run differs from scanSpec on {bad}, of scan_run2 on {bad2}"
  return (if bad == 0 && bad2 == 0 then 0 else 1)
