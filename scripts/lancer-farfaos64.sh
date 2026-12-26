#!/bin/sh
# Lance FarfaOS 64 dans QEMU (UEFI). Sous Ubuntu/Debian : sudo apt install qemu-system-x86 ovmf
#   sh lancer-farfaos64.sh         le disque farfaos64.img ou system-disk.img (les changements sont gardés)
#   sh lancer-farfaos64.sh --iso   l'image live farfaos64.iso (tout en mémoire, rien n'est gardé)
# Options à ajouter (dans n'importe quel ordre) pour chercher une panne :
#   --sans-son   sans carte son
#   --sans-kvm   sans KVM (processeur émulé, bien plus lent, surtout Chromium)
# Ce que dit le système est écrit dans farfaos64-serie.log.
cd "$(dirname "$0")"
CODE=/usr/share/OVMF/OVMF_CODE_4M.fd; VARS=/usr/share/OVMF/OVMF_VARS_4M.fd
[ -f "$CODE" ] || { CODE=/usr/share/OVMF/OVMF_CODE.fd; VARS=/usr/share/OVMF/OVMF_VARS.fd; }
[ -f "$CODE" ] || { echo "OVMF introuvable : sudo apt install ovmf"; exit 1; }
[ -f vars.fd ] || cp "$VARS" vars.fd
ISO=0; SON=1; KVM=1
for a in "$@"; do
  case "$a" in
    --iso) ISO=1 ;; --sans-son) SON=0 ;; --sans-kvm) KVM=0 ;;
    *) echo "option inconnue : $a (options : --iso --sans-son --sans-kvm)"; exit 1 ;;
  esac
done
ACCEL="-cpu Haswell"; [ $KVM = 1 ] && [ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host,migratable=off"
# l'image disque s'appelle farfaos64.img (zip de livraison) ou system-disk.img (GitHub)
IMG=farfaos64.img; [ -f "$IMG" ] || IMG=system-disk.img
if [ $ISO = 1 ]; then
  [ -f farfaos64.iso ] || { echo "farfaos64.iso introuvable dans ce dossier"; exit 1; }
  MEDIA="-drive id=disk0,file=farfaos64.iso,format=raw,if=none,media=cdrom,readonly=on -device ich9-ahci,id=ahci0 -device ide-cd,drive=disk0,bus=ahci0.0"
else
  [ -f "$IMG" ] || { echo "farfaos64.img ou system-disk.img introuvable dans ce dossier (ou lancez avec --iso)"; exit 1; }
  MEDIA="-drive id=disk0,file=$IMG,format=raw,if=none -device ich9-ahci,id=ahci0 -device ide-hd,drive=disk0,bus=ahci0.0"
fi
# Le son : une carte Intel HD Audio, entendue par PulseAudio / PipeWire, sinon ALSA.
if command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then SND=pa
elif [ -d /dev/snd ]; then SND=alsa; else SND=none; fi
SOUND="-audiodev $SND,id=snd0 -device intel-hda -device hda-output,audiodev=snd0"
[ $SON = 1 ] || SOUND=""
echo "FarfaOS 64 : ${ACCEL:-sans accélération}, son : $([ $SON = 1 ] && echo $SND || echo aucun)"
exec qemu-system-x86_64 $ACCEL -smp 2 -m 3G \
  -drive if=pflash,format=raw,readonly=on,file="$CODE" -drive if=pflash,format=raw,file=vars.fd \
  $MEDIA \
  -vga none -device VGA,xres=1920,yres=1080 -device rtl8139,netdev=net0 -netdev user,id=net0 \
  -device virtio-tablet-pci $SOUND -rtc base=utc -display gtk,zoom-to-fit=on -serial file:farfaos64-serie.log
