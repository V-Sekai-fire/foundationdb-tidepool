{
  description = "Tidepool on FoundationDB: the MMO server challenge's fishing game, and the database its world lives in";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-25.05";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-darwin" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in
    {
      devShells = forAllSystems (system:
        let
          pkgs = import nixpkgs { inherit system; };
        in
        {
          # The toolchain the tree builds with: gcc 16 (C++20 coroutines), cmake and ninja, the libraries
          # FoundationDB's configure requires, and the two things that make iterating bearable — sccache
          # for the objects and mold for the link.
          default = pkgs.mkShell {
            name = "tidepool-dev";
            packages = [
              pkgs.cmake
              pkgs.ninja
              pkgs.git
              pkgs.pkg-config
              pkgs.jemalloc
              pkgs.openssl
              pkgs.zlib
              pkgs.lz4
              pkgs.bzip2
              pkgs.boost
              pkgs.lld
              pkgs.mold
              pkgs.sccache
              pkgs.python3
            ];
            CMAKE_C_COMPILER_LAUNCHER = "sccache";
            CMAKE_CXX_COMPILER_LAUNCHER = "sccache";
          };
        });

      packages = forAllSystems (system:
        let
          pkgs = import nixpkgs { inherit system; };
        in
        {
          default = pkgs.stdenv.mkDerivation {
            pname = "tidepool";
            version = "0.1.0";
            src = ./.;
            nativeBuildInputs = [ pkgs.cmake pkgs.ninja pkgs.mold ];
            buildInputs = [ pkgs.jemalloc pkgs.openssl pkgs.zlib pkgs.lz4 pkgs.bzip2 ];
            cmakeFlags = [
              "-DCMAKE_BUILD_TYPE=Release"
              "-DWITH_ROCKSDB=OFF"
              "-DWITH_SWIFT=OFF"
              "-DBUILD_TESTING=OFF"
              "-DWITH_TLS=ON"
              "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold"
            ];
            installPhase = ''
              runHook preInstall
              mkdir -p "$out/bin" "$out/web"
              cp "$(find . -name fdbserver -type f -perm -u+x | head -1)" "$out/bin/"
              cp "$(find . -name fdbcli -type f -perm -u+x | head -1)" "$out/bin/"
              cp "$(find . -name tidepool_server -type f -perm -u+x | head -1)" "$out/bin/"
              cp "$(find . -name ws_bridge -type f -perm -u+x | head -1)" "$out/bin/"
              cp -r layers/tidepool/game/web/. "$out/web/"
              runHook postInstall
            '';
          };
        });
    };
}
