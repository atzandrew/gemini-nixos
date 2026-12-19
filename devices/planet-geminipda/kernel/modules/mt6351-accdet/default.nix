# mt6351-accdet.ko — MT6351 ACCDET headset jack detection (vendor 3.18
# CONFIG_ACCDET_EINT_IRQ port; docs/geminipda-jack-detect.md).
#
#   nix build .#packages.aarch64-linux.mt6351-accdet --print-out-paths --no-link
#   -> $out/mt6351-accdet.ko   (also $out/lib/modules/6.6.157/extra/)
#   -> $out/mt6797-gemini-pda.dtb  (DTB with the new accdet node, compile
#      check only; the module also works without it)
#
# Light build like mt6351-audpoke: the kernel derivation (same source,
# .config, GCC, flags) with `modules_prepare` + this one module instead of
# the full kernel build, so vermagic matches the flashed 6.6.157 kernel.
# KBUILD_MODPOST_WARN=1: no Module.symvers without a full build; with
# MODVERSIONS off the snd_jack / regmap / input symbols resolve by name at
# insmod time.
{ kernel }:

kernel.overrideAttrs (old: {
  name = "mt6351-accdet-${old.version}";

  buildFlags = [ ];
  preInstall = "";
  postInstall = "";
  dontFixup = true;

  buildPhase = ''
    runHook preBuild
    echo ":: modules_prepare (cwd $PWD)"
    make $makeFlags "''${makeFlagsArray[@]}" -j$NIX_BUILD_CORES modules_prepare

    echo ":: Building mt6351-accdet.ko"
    cp -r ${./.} mt6351-accdet-src
    chmod -R u+w mt6351-accdet-src
    make $makeFlags "''${makeFlagsArray[@]}" M="$PWD/mt6351-accdet-src" \
      KBUILD_MODPOST_WARN=1 W=1 modules

    vm="$(modinfo -F vermagic mt6351-accdet-src/mt6351-accdet.ko)"
    echo ":: vermagic: $vm"
    case "$vm" in
      "6.6.157 SMP preempt mod_unload aarch64"*) ;;
      *) echo "error: unexpected vermagic '$vm' (flashed kernel: 6.6.157 SMP preempt mod_unload aarch64)"; exit 1 ;;
    esac

    echo ":: DTB compile check (mt6797-gemini-pda.dtb with the accdet node)"
    make $makeFlags "''${makeFlagsArray[@]}" mediatek/mt6797-gemini-pda.dtb
    runHook postBuild
  '';

  installPhase = ''
    mkdir -p "$out/lib/modules/${old.version}/extra"
    install -m 644 mt6351-accdet-src/mt6351-accdet.ko "$out/mt6351-accdet.ko"
    install -m 644 mt6351-accdet-src/mt6351-accdet.ko \
      "$out/lib/modules/${old.version}/extra/mt6351-accdet.ko"
    dtb="$(find . -name mt6797-gemini-pda.dtb -path '*mediatek*' | head -1)"
    install -m 644 "$dtb" "$out/mt6797-gemini-pda.dtb"
  '';
})
