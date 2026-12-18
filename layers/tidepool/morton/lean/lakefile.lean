import Lake
open Lake DSL

-- The server's Morton kernels as Trust-Lean MicroC functions: specified and proved in Lean, emitted as C
-- through Trust-Lean's proved printer (V-Sekai-fire/trust-lean, our fork: main at 39a6c26, Lean v4.34.1).
package «garrison-morton» where

require TrustLean from git
  "https://github.com/V-Sekai-fire/trust-lean.git" @ "39a6c2672d2b32ad3acce34b3126ab6593d3cc93"

@[default_target]
lean_lib «GarrisonMorton» where
  roots := #[`GarrisonMorton, `GarrisonScan, `GarrisonBits, `GarrisonRow]
