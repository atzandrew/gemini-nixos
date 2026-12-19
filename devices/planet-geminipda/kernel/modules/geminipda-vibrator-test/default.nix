# geminipda-vibrator-test — module-only vibrator bring-up for the
# CURRENTLY FLASHED kernel (docs/geminipda-vibrator.md, "Test plan").
#
#   nix build .#packages.aarch64-linux.geminipda-vibrator-test --print-out-paths --no-link
#   -> $out/{ff-memless,regulator-haptic,mt6351-vibr-test}.ko + vibe-test.py
#
# Light build, same pattern as ../mt6351-probe: the kernel derivation
# (same source, .config, GCC) with `modules_prepare` + one M= dir instead
# of the full build, so vermagic matches the flashed 6.6.157 kernel.
# ff-memless.c and regulator-haptic.c are copied UNMODIFIED from the
# kernel tree (they are =n in the flashed config); mt6351-vibr-test.c
# registers the VIBR LDO + the regulator-haptic device at runtime, the
# job the DTS + mt6351-regulator.c do in the next boot image.
#
# KBUILD_MODPOST_WARN=1: no Module.symvers without a full build;
# MODVERSIONS is off, so symbols resolve by name at insmod time.
{ kernel }:

kernel.overrideAttrs (old: {
  name = "geminipda-vibrator-test-${old.version}";

  buildFlags = [ ];
  preInstall = "";
  postInstall = "";
  dontFixup = true;

  buildPhase = ''
    runHook preBuild
    make $makeFlags "''${makeFlagsArray[@]}" -j$NIX_BUILD_CORES modules_prepare

    cp -r ${./.} vib-src
    chmod -R u+w vib-src
    cp ../drivers/input/ff-memless.c vib-src/
    cp ../drivers/input/misc/regulator-haptic.c vib-src/
    make $makeFlags "''${makeFlagsArray[@]}" M="$PWD/vib-src" \
      KBUILD_MODPOST_WARN=1 modules

    for m in ff-memless regulator-haptic mt6351-vibr-test; do
      vm="$(modinfo -F vermagic vib-src/$m.ko)"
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
    for m in ff-memless regulator-haptic mt6351-vibr-test; do
      install -m 644 vib-src/$m.ko "$out/$m.ko"
      install -m 644 vib-src/$m.ko "$out/lib/modules/${old.version}/extra/$m.ko"
    done
    install -m 755 vib-src/vibe-test.py "$out/vibe-test.py"
  '';
})
