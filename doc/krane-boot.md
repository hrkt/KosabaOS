# KosabaOS on Lenovo IdeaPad Duet Chromebook (`krane` / MT8183)

> [!NOTE]
> 実機特有の操作（Developer Mode 切替の物理ボタン操作・隠しメニュー・実機情報採取）を含む最新版は [`doc/devices/krane.md`](devices/krane.md) にまとめました（デバイス別メモの一覧は [`doc/devices/README.md`](devices/README.md)）。

初代 Lenovo IdeaPad Duet Chromebook（開発コード名 `krane`、`kukui` 系、SoC: MediaTek MT8183）向けのボード層 `kernel/boards/krane/` と、Depthcharge ブート用 FIT / USB イメージ生成手順のメモ。

## 状態（実機未着時点）

- **QEMU / ホストで検証済み**:
  - `BOARD=krane` ビルド（ARM64 Linux `Image` ヘッダ、`text_offset=0x02000000`、`__bss_end <= 0x44000000`）
  - 位置独立な自己リロケーション（ロード先アドレスが `0x42000000` 以外でも自動で `0x42000000` へ移設）
  - EL2 → EL1 降格・GICv3 `GICR_TYPER` アフィニティ走査・DTB からの GIC / UART / PSCI / SimpleFB / xHCI / initrd 読み取り
  - `vm_map_fb()` の Normal Non-Cacheable（`MAIR_EL1 AttrIdx 2 = 0x44`）マッピングおよび `vm_map_ram()` による任意物理アドレス initrd マッピング
  - `make_rootfs.py --vtfront` による `/etc/VTFRONT` 同梱（起動時から `getty` → `vtcon` が SimpleFB 画面へ `nish>` と出力を自動表示）
  - クリーンルーム Intel xHCI 1.2 + USB 2.0（1 段ハブ＋複合デバイス対応）+ USB HID 1.11 Boot Keyboard ドライバ（`kernel/boards/krane/xhci.c`）：QEMU AArch64 (`-device qemu-xhci -device usb-kbd` および USB ハブ配下 `port 5.1`) にて USB キーボード入力のみから `write` → `iwac --kosaba --arch arm64 --out /tmp/hi /tmp/hi.c` → `chmod 755 /tmp/hi` → `run /tmp/hi` の実行まで通し確認済み
  - `tools/image/make_krane_fit.py` / `make_krane_usb.sh` による MT8183 最小 DTB・Depthcharge FIT（`krane.itb`）生成と、`kernel/common/fdt.c` での構造検証
- **実機確認事項**:
  - Depthcharge からの実機初回起動（`Ctrl+U`）
  - 実機 `/sys/firmware/fdt` の実測アドレス確認（`GIC` / `simple-framebuffer` の解像度・向き・ピクセル形式・`xHCI` ノード・`reserved-memory`）
  - 実機 MT8183 xHCI（Depthcharge 引き継ぎでの着脱式キーボード / USB-C ハブ認識）および eMMC / Wi-Fi / PMIC RTC

## MT8183 (`krane`) のメモリ・デバイス配置

Linux mainline `arch/arm64/boot/dts/mediatek/mt8183.dtsi` および `mt8183-kukui-krane*.dts` 準拠（DTB の `reg` が渡された場合は DTB 側を優先）:

| 領域 / デバイス | 物理アドレス | 備考 |
|---|---|---|
| GICv3 Distributor (GICD) | `0x0C000000` | `arm,gic-v3` `reg[0]` |
| GICv3 Redistributor (GICR) | `0x0C100000` | `arm,gic-v3` `reg[1]`（8 コア分、`GICR_TYPER` で現在コアを自動検出） |
| UART0 (デバッグシリアル) | `0x11002000` | `mediatek,mt8183-uart` / `mt6577-uart`（DTB `status="okay"` 時のみアクセス） |
| 物理 RAM 先頭 | `0x40000000` | 4 GiB（`0x40000000` 〜 `0x13FFFFFFF`） |
| KosabaOS カーネル | `0x42000000` 〜 `0x43FFFFFF` | 32 MiB（別アドレスにロードされても `start.S` が自己移設） |
| KosabaOS ページプール | `0x44000000` 〜 `0x49FFFFFF` | 96 MiB（MT8183 SCP 予約 `0x50000000` より手前） |
| MT8183 SCP 予約領域 | `0x50000000` 〜 `0x528FFFFF` | KosabaOS の固定配置とは衝突しない |
| SimpleFB / initrd | Depthcharge 引き継ぎ位置 | `vm_map_fb()` (NC) / `vm_map_ram()` (WB) で動的に恒等マップ |

## ビルドと USB 起動イメージの作成手順

### 1. FIT イメージ (`krane.itb`) の生成

```sh
# 最小 MT8183 DTB を使う場合
sh tools/image/make_krane_usb.sh

# 実機から吸い出した DTB や mainline の mt8183-kukui-krane-sku176.dtb を使う場合
sh tools/image/make_krane_usb.sh --dtb /path/to/mt8183-kukui-krane.dtb
```

`vboot-kernel-utils` と `cgpt` が入った Linux（Debian / Ubuntu 等）または ChromeOS 開発シェルでは、`--usb-img` を付けると署名済みの `build/krane/krane.kpart` とそのまま `dd` できる `build/krane/krane-usb.img` まで一括生成します。

```sh
sudo apt install vboot-kernel-utils cgpt
sh tools/image/make_krane_usb.sh --usb-img
sudo dd if=build/krane/krane-usb.img of=/dev/sdX bs=4M status=progress conv=fsync
```

### 2. 実機到着後の最初の準備（IdeaPad Duet 側）

1. Developer Mode へ切り替え、`crosh` (`Ctrl+Alt+T`) → `shell` で以下を実行:
   ```sh
   sudo enable_dev_usb_boot
   # ついでに実機の DTB を保存してビルドマシンへ持ち帰ると最も確実
   cp /sys/firmware/fdt ~/Downloads/krane-device.dtb
   ```
2. `krane-usb.img` を焼いた USB-C メモリを挿して再起動し、Developer 警告画面で **`Ctrl + U`** を押す。
3. Depthcharge が `krane.kpart`（FIT）を検証・展開し、SimpleFB 付きで KosabaOS へジャンプします。
   万一初期トラップが起きた場合も、SimpleFB 上端に赤い `KOSABAOS PANIC (krane)` 帯（`ESR` / `ELR` / `FAR`）を表示します。
