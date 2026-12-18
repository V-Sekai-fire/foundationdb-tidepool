import GarrisonMorton
import GarrisonScan
import GarrisonRow

/-! Writes the morton layer's `morton2d_gen.{h,c}` (`GarrisonMorton.funcs`) and `scan_run_gen.{h,c}`
(`GarrisonScan.scanRun`, `GarrisonScan.scanRun2`), printed by
Trust-Lean's proved printer (`emitFile`). CI runs it and fails on any difference from the committed files.

    lake env lean --run Export.lean [out-dir]   (default .., the morton layer root beside this lean/) -/

def main (args : List String) : IO Unit := do
  let dir := args.headD ".."
  let (h, c) := TrustLean.emitFile "morton2d_gen" "V-Sekai-fire/trust-lean 39a6c26" GarrisonMorton.funcs
  IO.FS.writeFile (dir ++ "/morton2d_gen.h") h
  IO.FS.writeFile (dir ++ "/morton2d_gen.c") c
  let (h2, c2) := TrustLean.emitFile "scan_run_gen" "V-Sekai-fire/trust-lean 39a6c26" [GarrisonScan.scanRun, GarrisonScan.scanRun2]
  IO.FS.writeFile (dir ++ "/scan_run_gen.h") h2
  IO.FS.writeFile (dir ++ "/scan_run_gen.c") c2
  let (h3, c3) := TrustLean.emitFile "row_gen" "V-Sekai-fire/trust-lean 39a6c26" GarrisonRow.funcs
  IO.FS.writeFile (dir ++ "/row_gen.h") h3
  IO.FS.writeFile (dir ++ "/row_gen.c") c3
  IO.println s!"wrote {dir}/morton2d_gen.h, morton2d_gen.c, scan_run_gen.h and scan_run_gen.c"
