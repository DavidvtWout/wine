{
  description = "Wine development environment";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { nixpkgs, ... }:
    let
      systems = [
        "aarch64-linux"
        "x86_64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in
    {
      devShells = forAllSystems (system:
        let
          pkgs = import nixpkgs { inherit system; };
        in
        {
          default = pkgs.mkShell {
            name = "wine-dev";

            # Reuse Wine's native and optional library dependencies, including
            # the appropriate MinGW toolchain for the host architecture.
            inputsFrom = [ pkgs.wineWow64Packages.stable ];

            packages = with pkgs; [
              autoconf
              ccache
              gdb
              git
              python3
            ];

            # These match the exceptions used by the Nixpkgs Wine build.
            hardeningDisable = [
              "bindnow"
              "format"
              "stackclashprotection"
            ];
          };
        });
    };
}
