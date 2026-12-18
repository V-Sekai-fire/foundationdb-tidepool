{
  description = "Tidepool: the MMO server challenge's fishing game, as a FoundationDB layer";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-25.05";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-darwin" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
      fdbVersion = "8.0.1";
      fdbRev = "9aaa93799b2b897c518ce6ffc91d8ed129c9a6d4"; # the 8.0.1 tag
      fdbRevision = "9aaa93799b2b897c518ce6ffc91d8ed129c9a6d4"; # upstream's 8.0.1 tag
      fdbHash = "sha256-1lwsm4z67ynba9dkyynk1nyhd86l4s90aki53bbhv59cv6prza6w";

      # Upstream FoundationDB is an input, not a copy kept in this repository. Change the revision and the
      # patch in patches/ is what has to be rechecked against it.
      toolchainFor = system:
        let
          pkgs = import nixpkgs { inherit system; };
          foundationdb = pkgs.fetchFromGitHub {
            owner = "apple";
            repo = "foundationdb";
            rev = fdbRevision;
            hash = fdbHash;
          };
          # The assembled tree: the release, the game in layers/, and the changes the game needs in
          # FoundationDB's own build and role dispatch.
          tidepoolSrc = pkgs.stdenv.mkDerivation {
            pname = "tidepool-src";
            version = "8.0.1";
            src = ./.;
            nativeBuildInputs = [ pkgs.git pkgs.patch ];
            buildPhase = ''
              runHook preBuild
              cp -r --no-preserve=mode ${foundationdb} upstream
              chmod -R u+w upstream
              patch -p1 -d upstream < $src/patches/0001-fdb-core.patch
              mkdir -p upstream/layers
              cp -r --no-preserve=mode $src/layers/tidepool upstream/layers/tidepool
              runHook postBuild
            '';
            installPhase = ''
              runHook preInstall
              cp -r upstream $out
              runHook postInstall
            '';
          };
        in
        { inherit pkgs tidepoolSrc; };

    in
    {
      devShells = forAllSystems (system:
        let
          t = toolchainFor system;
        in
        {
          default = t.pkgs.mkShell {
            name = "tidepool-dev";
            packages = [
              t.pkgs.cmake t.pkgs.ninja t.pkgs.git t.pkgs.patch t.pkgs.pkg-config
              t.pkgs.jemalloc t.pkgs.openssl t.pkgs.zlib t.pkgs.lz4 t.pkgs.bzip2
              t.pkgs.boost t.pkgs.lld t.pkgs.mold t.pkgs.sccache t.pkgs.python3
            ];
            CMAKE_C_COMPILER_LAUNCHER = "sccache";
            CMAKE_CXX_COMPILER_LAUNCHER = "sccache";
          };
        });

      packages = forAllSystems (system:
        let
          t = toolchainFor system;
        in
        {
          default = t.pkgs.stdenv.mkDerivation {
            pname = "tidepool";
            version = "8.0.1";
            src = t.tidepoolSrc;
            nativeBuildInputs = [ t.pkgs.cmake t.pkgs.ninja t.pkgs.mold ];
            buildInputs = [ t.pkgs.jemalloc t.pkgs.openssl t.pkgs.zlib t.pkgs.lz4 t.pkgs.bzip2 ];
            cmakeFlags = [
              "-DCMAKE_BUILD_TYPE=Release"
              "-DWITH_ROCKSDB=ON"
              "-DWITH_SWIFT=OFF"
              "-DBUILD_TESTING=OFF"
              "-DBUILD_BENCHMARKS=OFF"
              "-DBUILD_C_BINDING=OFF"
              "-DBUILD_PYTHON_BINDING=OFF"
              "-DWITH_TLS=ON"
              "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold"
            ];
            installPhase = ''
              runHook preInstall
              mkdir -p $out/bin $out/share/tidepool
              cp build/bin/fdbserver build/bin/fdbcli build/bin/tidepool_bot build/bin/ws_bridge $out/bin/
              # The binaries carry compressed debug sections; stripping is most of their size.
              strip --strip-debug $out/bin/* || true
              cp -r $src/layers/tidepool/game/web $out/share/tidepool/web
              cp -r $src/layers/tidepool/game/data $out/share/tidepool/data
              cp $src/layers/tidepool/game/terrain.txt $out/share/tidepool/
              runHook postInstall
            '';
          };
        });
    };
}
