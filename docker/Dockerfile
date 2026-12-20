# KosabaOS (QEMU virt) を Docker コンテナで動かす試作。
#
# ビルドはリポジトリ直下をコンテキストにする:
#   docker build -f docker/Dockerfile \
#     --build-arg KERNEL_VERSION=$(git rev-parse --short=7 HEAD) \
#     --build-arg KOSABA_BUILD_NUMBER=$(git rev-list --count HEAD) \
#     -t kosabaos .
# 実行:
#   docker run --rm -it kosabaos
# 詳しくは docker/README.md。
#
# 構成はマルチステージ。builder でカーネル (virt) と
# rootfs.img をソースから生成し、runtime には QEMU と
# 成果物だけを入れる。生成済み成果物を取り込む形に
# しないのは、イメージの中身がソースと対応することと、
# IwaC 一式 (iwac 本体、OpenBSD 移植ツール、libc) と
# tako + Microsoft BASIC は builder が公開リポジトリから
# 固定コミットを取得してビルドし、rootfs へ入れる
# (web-demo と同じ)。
# ikesu / nami 等の素材依存プログラムは入らない。

FROM debian:bookworm-slim AS builder

# riscv64-linux-gnu-gcc が build.sh のシステムツール経路に
# 当たる。python3 は make_sd_image.py / make_rootfs.py 用。
# libc6-dev はホスト iwac のリンクに要る (--no-install-recommends
# では gcc だけでは Scrt1.o / crti.o が入らない)。
# cc65 は tako の basic.bin 組み立てに使う。
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      gcc-riscv64-linux-gnu gcc libc6-dev python3 git ca-certificates cc65 \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# バージョン番号は VERSION ファイルが正本。git ハッシュと
# ビルド番号は .git をコンテキストに入れないので build-arg
# で受ける (省略すると unknown 表示になる)。
ARG KERNEL_VERSION=unknown
ARG KOSABA_BUILD_NUMBER=unknown
RUN sh tools/build/build-iwac-materials.sh \
 && sh tools/build/build-tako-materials.sh \
 && BOARD=virt BUILD_NO_RUN=1 KERNEL_VERSION="$KERNEL_VERSION" \
      KOSABA_BUILD_NUMBER="$KOSABA_BUILD_NUMBER" ./build.sh \
 && python3 tools/image/make_rootfs.py --board virt \
      --kernel-version "$KERNEL_VERSION" \
      --build-number "$KOSABA_BUILD_NUMBER"

FROM debian:bookworm-slim

# qemu-system-misc が qemu-system-riscv64 を含む。
# -bios default の OpenSBI ファームウェアは依存の
# qemu-system-data が /usr/share/qemu/ へ置くものを読む。
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      qemu-system-misc \
 && rm -rf /var/lib/apt/lists/*

COPY --from=builder /src/build/riscv64/kernel.bin /opt/kosabaos/kernel.bin
COPY --from=builder /src/build/riscv64/rootfs.img /opt/kosabaos/rootfs.img
COPY docker/entrypoint.sh /usr/local/bin/kosabaos-entrypoint
RUN chmod +x /usr/local/bin/kosabaos-entrypoint

# /mnt/sd の FAT イメージは /data/sd.img に置く。ボリュームを
# 付けると永続化でき、付けなければコンテナ内の一時コピーで
# 動く (entrypoint が初回に rootfs.img から複製する)。
VOLUME ["/data"]

ENTRYPOINT ["/usr/local/bin/kosabaos-entrypoint"]
