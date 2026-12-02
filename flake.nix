{
  description = "ESP32-S3 WiFi -> USB-NIC proxy for Blackmagic camera REST API";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    # only used for its tools.nix (fetches the toolchains listed in IDF's tools.json)
    esp-dev = {
      url = "github:mirrexagon/nixpkgs-esp-dev";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs = { self, nixpkgs, esp-dev }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      lib = pkgs.lib;

      idfVersion = "v6.1";
      idfSrc = pkgs.fetchFromGitHub {
        owner = "espressif";
        repo = "esp-idf";
        rev = idfVersion;
        hash = "sha256-6+mPhof81Yrre8CFar33ufzmPHedSnVfTG5G9A6MbYM=";
        fetchSubmodules = true;
      };

      allTools = pkgs.callPackage "${esp-dev}/pkgs/esp-idf/tools.nix" {
        toolSpecList = (builtins.fromJSON (builtins.readFile "${idfSrc}/tools/tools.json")).tools;
        versionSuffix = "esp-idf-${idfVersion}";
        # only gdb builds use these; gone from unstable, gdb not included
        python310 = pkgs.python3;
        python311 = pkgs.python3;
        python312 = pkgs.python3;
      };
      tools = lib.getAttrs [ "xtensa-esp-elf" "esp-rom-elfs" ] allTools;
      # clang-tidy/clang-format with the Xtensa target (tools/lint)
      espClang = allTools.esp-clang;
      toolEnv = lib.mergeAttrsList (lib.mapAttrsToList (_: t: t.exportVars) tools);

      # IDF tree in the store, with a git tag so IDF's version detection works
      esp-idf = pkgs.runCommand "esp-idf-${idfVersion}" { nativeBuildInputs = [ pkgs.git ]; } ''
        cp -r ${idfSrc} $out
        chmod -R u+w $out
        cd $out
        git init -q .
        export GIT_AUTHOR_DATE="1970-01-02T00:00:00Z" GIT_COMMITTER_DATE="1970-01-02T00:00:00Z"
        git -c user.email=nix@localhost -c user.name=nix commit -q --allow-empty -m idf
        git tag ${idfVersion}
        mkdir -p etc
        printf '[safe]\n\tdirectory = %s\n' "$out" > etc/gitconfig
      '';

      python = pkgs.python3.withPackages (ps: with ps; [
        pip setuptools packaging click rich-click pyserial cryptography pyparsing
        pyelftools construct rich psutil tree-sitter tree-sitter-grammars.tree-sitter-c
        esp-idf-size freertos-gdb
        # deps of idf-component-manager / esptool with native code or worth pinning via nix
        pydantic pydantic-settings pyyaml requests requests-file requests-toolbelt
        ruamel-yaml jsonref tqdm truststore colorama reedsolo bitstring intelhex
      ]);
    in {
      packages.${system} = { inherit esp-idf; esp-clang = espClang; } // tools;

      devShells.${system}.default = pkgs.mkShell {
        packages = [ python pkgs.git pkgs.cmake pkgs.ninja pkgs.dfu-util pkgs.ccache pkgs.go pkgs.go-tools pkgs.just espClang ]
          ++ builtins.attrValues tools;

        env = toolEnv // {
          IDF_PATH = "${esp-idf}";
          ESP_IDF_VERSION = lib.removePrefix "v" idfVersion; # normally set by export.sh
          IDF_TOOLS_PATH = "${esp-idf}/tools";
          IDF_PYTHON_CHECK_CONSTRAINTS = "no";
          GIT_CONFIG_SYSTEM = "${esp-idf}/etc/gitconfig";
        };

        shellHook = ''
          venv="$PWD/.venv-idf"
          stamp="${python}:${./nix/idf-requirements.txt}:${./nix/espidf.constraints.v6.1.txt}"
          if [ "$(cat "$venv/.stamp" 2>/dev/null)" != "$stamp" ]; then
            echo "setting up $venv (IDF ${idfVersion} python tools)..." >&2
            rm -rf "$venv"
            ${python}/bin/python -m venv --system-site-packages "$venv"
            "$venv/bin/pip" install -q --disable-pip-version-check \
              -c ${./nix/espidf.constraints.v6.1.txt} -r ${./nix/idf-requirements.txt} >&2 \
              && echo "$stamp" > "$venv/.stamp"
          fi
          unset SOURCE_DATE_EPOCH # nix sets 1980; keep real build dates in the app descriptor
          export IDF_PYTHON_ENV_PATH="$venv"
          export PATH="$venv/bin:$IDF_PATH/tools:$IDF_PATH/components/espcoredump:$IDF_PATH/components/partition_table:$IDF_PATH/components/app_update:$PATH"
        '';
      };
    };
}
