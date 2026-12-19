# gemini-leds — leds-aw9120.ko + leds-mt6351.ko, the Gemini PDA indicator
# LEDs as LED class devices (docs/geminipda-leds.md).
#
#   nix build .#packages.aarch64-linux.gemini-leds --print-out-paths --no-link
#   -> $out/leds-aw9120.ko, $out/leds-mt6351.ko
#      (also $out/lib/modules/6.6.157/extra/)
#
# Light build, same pattern as ../mt6351-gauge: the kernel derivation
# (same source, .config, GCC, makeFlags) with `modules_prepare` + these
# modules only, so vermagic matches the flashed 6.6.157 kernel. Both
# modules only need DT nodes (mt6797-gemini-pda.dts: &i2c3 aw9120@2c and
# pwrap/mt6351-leds), which come with the boot image.
{ kernel }:

kernel.overrideAttrs (old: {
  name = "gemini-leds-${old.version}";

  buildFlags = [ ];
  preInstall = "";
  postInstall = "";
  dontFixup = true;

  buildPhase = ''
    runHook preBuild
    echo ":: modules_prepare (cwd $PWD)"
    make $makeFlags "''${makeFlagsArray[@]}" -j$NIX_BUILD_CORES modules_prepare

    echo ":: Building leds-aw9120.ko leds-mt6351.ko"
    cp -r ${./.} gemini-leds-src
    chmod -R u+w gemini-leds-src
    make $makeFlags "''${makeFlagsArray[@]}" M="$PWD/gemini-leds-src" \
      KBUILD_MODPOST_WARN=1 W=1 modules

    for m in leds-aw9120 leds-mt6351; do
      vm="$(modinfo -F vermagic gemini-leds-src/$m.ko)"
      echo ":: $m vermagic: $vm"
      case "$vm" in
        "6.6.157 SMP preempt mod_unload aarch64"*) ;;
        *) echo "error: unexpected vermagic '$vm'"; exit 1 ;;
      esac
    done
    runHook postBuild
  '';

  installPhase = ''
    mkdir -p "$out/lib/modules/${old.version}/extra"
    for m in leds-aw9120 leds-mt6351; do
      install -m 644 gemini-leds-src/$m.ko "$out/$m.ko"
      install -m 644 gemini-leds-src/$m.ko "$out/lib/modules/${old.version}/extra/$m.ko"
    done
  '';
})
