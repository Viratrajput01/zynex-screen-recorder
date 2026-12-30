#!/usr/bin/env bash
# Needs: clang/lld/llvm 18, python3, and these variables:
#   OO_PS4_TOOLCHAIN  OpenOrbis v0.5.4
#   PS4_PAYLOAD_SDK   ps4-payload-dev/sdk at ec404898, installed
#   GOLDHEN_SDK       GoldHEN_Plugins_SDK at bcea3c7e, built
#   VOAAC             folder with include/ and libvo-aacenc.a (mstorsjo/vo-aacenc a277487e)
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 ORBISCAST_GOOGLE_CLIENT_ID= ORBISCAST_GOOGLE_CLIENT_SECRET=
sed "s|/opt/vo-aacenc/include|$VOAAC/include|" "$ROOT/scripts/build-ps4.sh" > "$ROOT/scripts/.build-ps4.local.sh"
python3 "$ROOT/scripts/embed-web.py" "$ROOT/build/generated"
set -euo pipefail
mkdir -p $ROOT/build/out $ROOT/build/stage/sce_sys/about $ROOT/build/stage/sce_module
      echo "=== [1/4] Building orbiscast-daemon.elf (PS4) ==="
      AR_BIN=$(command -v llvm-ar || command -v ar)
      CC="$PS4_PAYLOAD_SDK/bin/orbis-clang" AR="$AR_BIN" BEARSSL_DIR=$ROOT/third_party/bearssl \
        bash $ROOT/scripts/build-bearssl.sh $ROOT/build/out/libbearssl-ps4.a $ROOT/build/out/bearssl-ps4-obj
      VO_AACENC_LIB=$VOAAC/libvo-aacenc.a BEARSSL_LIB=$ROOT/build/out/libbearssl-ps4.a \
        ORBISCAST_VERSION=01.07 bash $ROOT/scripts/.build-ps4.local.sh $ROOT/build/generated/include $ROOT/build/out/orbiscast-daemon.elf
      OBJDUMP=$(command -v llvm-objdump || command -v objdump || echo $PS4_PAYLOAD_SDK/bin/llvm-objdump)
      $OBJDUMP -d --disassemble-symbols=__kernel_init $ROOT/build/out/orbiscast-daemon.elf > /tmp/kinit.dis
      for fw in 0x13520000 0x14000000 0x14020000 0x14040000; do
        grep -qi "$fw" /tmp/kinit.dis || { echo "ERROR: PS4_PAYLOAD_SDK missing $fw in __kernel_init (update to ps4-payload-dev/sdk ec40489+)" >&2; exit 1; }
      done
      rm -f /tmp/kinit.dis

      echo "=== [2/4] Building orbiscast_audio_tap.prx (PS4) ==="
      TC=$OO_PS4_TOOLCHAIN
      GH=$GOLDHEN_SDK
      clang -D__FINAL__=1 --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -Wall -Wextra \
        -D__USE_PRINTF__ -D_BSD_SOURCE=1 -D__BSD_VISIBLE=1 -D__PS4__=1 -DOO=1 -D__OPENORBIS__=1 \
        -isysroot $TC -isystem $TC/include -I$GH/include -I$ROOT/src/audio \
        -c $ROOT/plugin/orbiscast_audio_tap.c -o $ROOT/build/out/audio_tap.o
      ld.lld -m elf_x86_64 -pie -e _init --script $TC/link.x --eh-frame-hdr \
        -L$TC/lib -L$GH \
        $GH/build/crtprx.o $ROOT/build/out/audio_tap.o \
        -lSceLibcInternal -lGoldHEN_Hook -lkernel -lSceSysmodule \
        -o $ROOT/build/out/audio_tap.elf
      $TC/bin/linux/create-fself -in $ROOT/build/out/audio_tap.elf --out $ROOT/build/out/audio_tap.oelf --lib $ROOT/build/out/orbiscast_audio_tap.prx --paid 0x3800000000000011

      echo "=== [3/4] Building OrbisCast .pkg (PS4) ==="
      clang --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -O2 -Wall -Wextra \
        -DORBISCAST_VERSION=\"01.07\" \
        -DORBISCAST_GOOGLE_CLIENT_ID=\"\" \
        -DORBISCAST_GOOGLE_CLIENT_SECRET=\"\" \
        -isysroot $TC -isystem $TC/include \
        -c $ROOT/launcher/main.c -o $ROOT/build/out/launcher.o
      ld.lld -m elf_x86_64 -pie --script $TC/link.x --eh-frame-hdr \
        -L$TC/lib $ROOT/build/out/launcher.o $TC/lib/crt1.o \
        -lc -lm -lkernel -lSceNet -lSceHttp -lSceSsl -lSceImeDialog -lScePad -lSceUserService -lSceSystemService -lSceSysmodule -lSceCommonDialog -lSceWebBrowserDialog -lSceMsgDialog -lSceVideoOut \
        -o $ROOT/build/out/launcher.elf
      $TC/bin/linux/create-fself -in $ROOT/build/out/launcher.elf --out $ROOT/build/out/launcher.oelf --eboot $ROOT/build/stage/eboot.bin --paid 0x3800000000000011

      PKGT=$TC/bin/linux/PkgTool.Core
      $PKGT sfo_new $ROOT/build/stage/sce_sys/param.sfo
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo APP_TYPE --type Integer --maxsize 4 --value 1
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo APP_VER --type Utf8 --maxsize 8 --value 01.07
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo ATTRIBUTE --type Integer --maxsize 4 --value 0
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo CATEGORY --type Utf8 --maxsize 4 --value gd
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo CONTENT_ID --type Utf8 --maxsize 48 --value IV0000-ZYNX00001_00-ZYNEXRECORDER000
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo SYSTEM_VER --type Integer --maxsize 4 --value 0
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo TITLE --type Utf8 --maxsize 128 --value Zynex
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo TITLE_ID --type Utf8 --maxsize 12 --value ZYNX00001
      $PKGT sfo_setentry $ROOT/build/stage/sce_sys/param.sfo VERSION --type Utf8 --maxsize 8 --value 01.07

      cp $ROOT/assets/icon0.png $ROOT/build/stage/sce_sys/icon0.png
      cp $ROOT/assets/yt.raw $ROOT/build/stage/yt.raw
      cp $ROOT/assets/logo.raw $ROOT/build/stage/logo.raw
      cp $ROOT/assets/pic1.png $ROOT/build/stage/sce_sys/pic1.png
      cp $TC/src/modules/libc.prx $ROOT/build/stage/sce_module/libc.prx
      cp $TC/src/modules/libSceFios2.prx $ROOT/build/stage/sce_module/libSceFios2.prx
      cp $TC/samples/dialogs/sce_sys/about/right.sprx $ROOT/build/stage/sce_sys/about/right.sprx
      cp $ROOT/assets/fonts/inter-regular.ttf $ROOT/build/stage/oc_font_reg.ttf
      cp $ROOT/assets/fonts/inter-semibold.ttf $ROOT/build/stage/oc_font_sb.ttf
      cp $ROOT/build/generated/pages/index.html $ROOT/build/stage/oc_index.html
      cp $ROOT/build/generated/pages/app.html $ROOT/build/stage/oc_app.html
      cp $ROOT/build/generated/pages/overlay.html $ROOT/build/stage/oc_overlay.html
      echo > $ROOT/build/stage/oc_oauth.js
      cp $ROOT/build/out/orbiscast-daemon.elf $ROOT/build/stage/orbiscast-daemon.elf
      cp $ROOT/build/out/orbiscast_audio_tap.prx $ROOT/build/stage/orbiscast_audio_tap.prx

      $TC/bin/linux/create-gp4 -out $ROOT/build/stage/pkg.gp4 --content-id=IV0000-ZYNX00001_00-ZYNEXRECORDER000 \
        --files "eboot.bin sce_sys/param.sfo sce_sys/icon0.png sce_sys/pic1.png sce_sys/about/right.sprx sce_module/libc.prx sce_module/libSceFios2.prx orbiscast-daemon.elf orbiscast_audio_tap.prx oc_font_reg.ttf oc_font_sb.ttf oc_index.html oc_app.html oc_overlay.html oc_oauth.js logo.raw yt.raw"
      (cd $ROOT/build/stage && $PKGT pkg_build $ROOT/build/stage/pkg.gp4 $ROOT/build/out)
      mv $ROOT/build/out/IV0000-ZYNX00001_00-ZYNEXRECORDER000.pkg $ROOT/build/out/Zynex-Screen-Recorder-v01.07.pkg
      $PKGT pkg_validate $ROOT/build/out/Zynex-Screen-Recorder-v01.07.pkg

