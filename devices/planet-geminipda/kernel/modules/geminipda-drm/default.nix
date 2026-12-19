# geminipda-drm.ko — light build of the display driver from the kernel delta
# (zero-copy scanout work, docs/geminipda-zero-copy.md).
#
#   nix build .#packages.aarch64-linux.geminipda-drm --print-out-paths --no-link
#   -> $out/geminipda-drm.ko   (also $out/lib/modules/6.6.157/updates/)
#
# Same pattern as ../mt6351-gauge: the kernel derivation (same source,
# .config, GCC, makeFlags) with its build replaced by `modules_prepare` +
# this one module, built out of tree from the delta's geminipda-drm.c and
# its two panel init tables. vermagic must match the flashed kernel
# ("6.6.157 SMP preempt mod_unload aarch64"); MODVERSIONS/signing are off.
# Install over /lib/modules/6.6.157/updates/geminipda-drm.ko (depmod -a).
{ kernel }:

let
  tiny = ../../delta/drivers/gpu/drm/tiny;
in
kernel.overrideAttrs (old: {
  name = "geminipda-drm-module-${old.version}";

  buildFlags = [ ];
  preInstall = "";
  postInstall = "";
  dontFixup = true;

  buildPhase = ''
    runHook preBuild
    echo ":: modules_prepare (cwd $PWD)"
    make $makeFlags "''${makeFlagsArray[@]}" -j$NIX_BUILD_CORES modules_prepare

    echo ":: Building geminipda-drm.ko"
    mkdir gpd-src
    cp ${tiny}/geminipda-drm.c ${tiny}/geminipda-ssd2092-init.h \
       ${tiny}/geminipda-nt36672-init.h gpd-src/
    echo 'obj-m += geminipda-drm.o' > gpd-src/Kbuild
    chmod -R u+w gpd-src
    make $makeFlags "''${makeFlagsArray[@]}" M="$PWD/gpd-src" \
      KBUILD_MODPOST_WARN=1 W=1 modules

    vm="$(modinfo -F vermagic gpd-src/geminipda-drm.ko)"
    echo ":: vermagic: $vm"
    case "$vm" in
      "6.6.157 SMP preempt mod_unload aarch64"*) ;;
      *) echo "error: unexpected vermagic '$vm'"; exit 1 ;;
    esac
    modinfo -F parm gpd-src/geminipda-drm.ko | grep -q '^zero_copy:' || {
      echo "error: zero_copy parameter missing"; exit 1; }
    runHook postBuild
  '';

  installPhase = ''
    mkdir -p "$out/lib/modules/${old.version}/updates"
    install -m 644 gpd-src/geminipda-drm.ko "$out/geminipda-drm.ko"
    install -m 644 gpd-src/geminipda-drm.ko \
      "$out/lib/modules/${old.version}/updates/geminipda-drm.ko"
  '';
})
