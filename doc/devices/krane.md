# Lenovo IdeaPad Duet Chromebook 初代 (`krane` / MT8183)

初代 Lenovo IdeaPad Duet Chromebook（型番 CT-X636F、ボード名 `krane` / `kukui` 系、SoC: MediaTek MT8183、アーキテクチャ: ARM64）に特有の操作・ハマりどころ・ブート手順・実測情報のまとめ。

対応ボード層: `kernel/boards/krane/`  
イメージ生成スクリプト: `tools/image/make_krane_usb.sh`・`tools/image/make_krane_fit.py`

---

## 1. 実機特有の操作とハマりどころ

### Developer Mode への切り替え（タブレット型特有の制限）

- **着脱式キーボードの `Esc + 更新 + 電源` は効かない**: タブレット型 Chromebook のセキュリティ仕様により、マグネット接続キーボードからはリカバリ／Developer Mode へ入れない。**本体側の物理ボタン操作が必須**。
- **電源を完全に切る**: キーボードと USB ケーブルを外し、画面右下の電源メニュー（または電源ボタン 3 秒長押し →「シャットダウン」、強制オフは 10 秒以上長押し）で完全に電源を切る。
- **音量バーの「上下同時押し」のコツ**: 音量ボタンは 1 本のシーソー型バーに見えるが内部に上下 2 つのスイッチがある。真ん中を押すと片方に傾いて失敗しやすいため、**指 2 本（人差し指＋中指）でバーの上端と下端を真っ直ぐ押し込む**（または机に置いて親指の腹で全体を均等に押す）。
- **リカバリ画面の起動**: 音量上＋音量下を両方沈めたまま **電源ボタンも同時に 10 秒ほど長押し** → リカバリ画面（USB 挿入案内）が出たら離す。
- **隠しメニュー（「OS の確認をオフにする」）の出し方**:
  - リカバリ画面で音量下を押すだけでは「デバッグ情報を表示する / キャンセル / 言語」しか出ない。
  - その画面で **音量上＋音量下を 1〜2 秒同時押し**（電源は押さない）、またはキーボードを付けて **`Ctrl + D`** を押すと、**「OS の確認をオフにすることを確認する」** 画面へ切り替わる。
  - 音量ボタンで確定を選び **電源ボタン** で決定すると Powerwash（初期化）と再起動が走り、Developer Mode になる。

### ChromeOS イメージのバックアップは不要

- KosabaOS は **USB メモリから起動（`Ctrl + U`）** する方式のため、内蔵 eMMC の ChromeOS を書き換えない（USB を抜いて起動すればいつでも ChromeOS に戻る）。
- 万一内蔵ストレージを消しても、Google 公式の「Chromebook リカバリ ユーティリティ」から純正 `krane` イメージでいつでも復旧可能。

### ChromeOS シェルでの実機情報採取と USB ブート有効化

- **シェルの開き方**: ChromeOS 起動後（警告画面は数秒待つか `Ctrl + D`）、`Ctrl + Alt + T` (`crosh`) → `shell`。新しい ChromeOS で `crosh` から `shell` に入れない場合は、キーボードの **`Ctrl + Alt + →`（上段の進むキー / F2 相当）** で VT2 黒画面へ移り `chronos` でログインする（元の画面へ戻るには **`Ctrl + Alt + ←` / F1 相当**）。
- **ホーム直下 `~/Downloads` への書き出し失敗に注意**: ChromeOS の版や VT2 権限によって `~/Downloads` へ直接書けない場合がある。いったん `/tmp` へ書き出してから、自動マウントされた USB メモリ（`/media/removable/<ラベル>/`）へコピーするのが確実。
- まとめたスクリプト [`tools/image/krane-chromeos-dump.sh`](../../tools/image/krane-chromeos-dump.sh) を使う場合（ChromeOS は `/tmp` 等が `noexec` のため `sh` 経由で実行）:
  ```sh
  sh krane-chromeos-dump.sh
  ```
- 手動で打つ場合:

```sh
# 1. USB ブート有効化（確認が 1 になれば OK）
sudo crossystem dev_boot_usb=1
crossystem dev_boot_usb

# 2. 実機ハードウェア情報の採取（クリーンルーム開発の正本）
sudo cp /sys/firmware/fdt /tmp/krane-device.dtb
lsusb > /tmp/krane-lsusb.txt
sudo dmesg > /tmp/krane-dmesg.txt

# 3. USB メモリへコピー
ls /media/removable
sudo cp /tmp/krane-device.dtb /tmp/krane-lsusb.txt /tmp/krane-dmesg.txt /media/removable/<ラベル>/
sync
```

---

## 2. KosabaOS イメージ生成・署名・USB 起動手順

### 2.1 FIT イメージ (`krane.itb`) の生成（開発機側）

```sh
# 最小 MT8183 DTB を使う場合
sh tools/image/make_krane_usb.sh

# 実機から採取した krane-device.dtb を埋め込む場合（推奨）
sh tools/image/make_krane_usb.sh --dtb /path/to/krane-device.dtb
```

`build/krane/` に `kernel.bin`・`rootfs.img`（`ETC/VTFRONT` および `iwac`/`libc` 同梱）・`krane.itb`・`bootloader.bin`・`kcmdline` が生成される。

### 2.2 ChromeOS 署名 (`krane.kpart`) と USB-C メモリへの書き込み

`vbutil_kernel`（または `futility`）と `cgpt` が入った Linux PC（`sudo apt install vboot-kernel-utils cgpt`）または Chromebook 本体の開発シェルで署名・書き込みを行う。

まとめたスクリプト [`tools/image/krane-chromeos-flash.sh`](../../tools/image/krane-chromeos-flash.sh) を使う場合（内蔵 `mmcblk*` 誤爆防止ガード付き）:
```sh
sh krane-chromeos-flash.sh /tmp/krane-files /dev/sda
```

2 パーティション USB 作成済みの 2 回目以降の更新には、`build/krane/update.sh`（元ファイル: [`tools/image/krane-update.sh`](../../tools/image/krane-update.sh)）を `krane.kpart` と一緒に USB の FAT32 領域へ入れておくと、Chromebook 側で 1 行で更新できる：
```sh
# 初回（自動で /mnt/stateful_partition/kflash.sh にも保存される）
mkdir -p /tmp/u && mount /dev/sda3 /tmp/u && sh /tmp/u/update.sh

# 2 回目以降（mount/dd/umount/reboot まで全自動）
sh /mnt/stateful_partition/kflash.sh -r
```

手動で打つ場合:

```sh
# 署名 (vbutil_kernel が直接ある場合は先頭の futility を省く)
futility vbutil_kernel --pack krane.kpart \
  --keyblock /usr/share/vboot/devkeys/kernel.keyblock \
  --signprivate /usr/share/vboot/devkeys/kernel_data_key.vbprivk \
  --version 1 \
  --vmlinuz krane.itb \
  --bootloader bootloader.bin \
  --config kcmdline \
  --arch arm

# USB メモリ (/dev/sdX: 必ず lsblk で内蔵 eMMC mmcblk0 でないことを確認) へ GPT 作成・書き込み
sudo cgpt create /dev/sdX
sudo cgpt add -i 1 -t kernel -b 8192 -s 65536 -l KosabaOS -S 1 -T 5 -P 10 /dev/sdX
sudo dd if=krane.kpart of=/dev/sdX1 bs=4M status=progress conv=fsync
```

（※ Linux PC 上でリポジトリごとビルドできる場合は `sh tools/image/make_krane_usb.sh --usb-img` で `build/krane/krane-usb.img` まで一括生成し、`sudo dd if=build/krane/krane-usb.img of=/dev/sdX bs=4M status=progress conv=fsync` だけで完了する。）

### 2.3 実機起動と動作確認

1. USB-C メモリを挿して再起動し、Developer 警告画面で **`Ctrl + U`** を押す。
2. Depthcharge が `krane.kpart`（FIT）を展開し、SimpleFB 付きで KosabaOS を起動する。
   - `/etc/VTFRONT` が同梱されているため、起動直後から `vtcon` が SimpleFB 画面へ `nish>` プロンプトを表示する。
   - 万一初期例外が起きた場合は、画面上端に赤い `KOSABAOS PANIC (krane)` 帯（`ESR` / `ELR` / `FAR`）を表示する。
3. キーボード入力ができたら、`nish>` 上で `iwac` の Hello World を試せる：
   ```sh
   write /tmp/hi.c int main(void){putc(72);putc(73);putc(33);putc(10);return 0;}
   iwac --kosaba --arch arm64 --out /tmp/hi /tmp/hi.c
   chmod 755 /tmp/hi
   run /tmp/hi
   ```

---

## 3. ハードウェア構成・メモリ配置と実測ステータス

実機 `google,krane-sku176`（型番 CT-X636F、`model = "MediaTek krane sku176 board"`、ファームウェア `Google_Krane.12573.351.0`、`sku-id = 176 (0xb0)`、`board-id = 6`、`ram-code = 6`）から採取した `/sys/firmware/fdt`・`lsusb`・`dmesg` の実測値を正本とし、起動時に Depthcharge が渡す DTB / coreboot table から `boot.c` が各物理アドレスと属性を実行時取得する設計。

| 項目 / デバイス | 実測値 / 取得元（`google,krane-sku176`） | 状態 |
|---|---|---|
| CPU 構成 | Cortex-A53 × 4 (`0x410fd034`, aff `0x0..0x3`) + Cortex-A73 × 4 (`0x410fd092`, aff `0x100..0x103`)。A73 の `CNTVCT` トラップ回避のため KosabaOS は `CNTPCT_EL0` を使用 | 実測済み |
| 物理 RAM (`/memory`) | 4 GiB: `[0x40000000, +0x14600000]`・`[0x54700000, +0xAB700000]`・`[0x100000000, +0x40000000]` | 実測済み |
| カーネル固定配置 | `0x42000000`〜`0x43FFFFFF`（32 MiB、`start.S` が自己移設） | QEMU 検証済み |
| ページプール | `0x44000000`〜`0x49FFFFFF`（96 MiB、`0x50000000`〜`0x528FFFFF` SCP 予約領域より下） | QEMU 検証済み |
| GICv3 (`arm,gic-v3`) | GICD `0x0C000000` (256 KiB) / GICR `0x0C100000` (2 MiB, CPU0..7 分) | 実測済み |
| PSCI (`/psci`) | `arm,psci-1.0`、`method = "smc"` | 実測済み |
| UART0 (`mediatek,mt8183-uart`) | `/soc/serial@11002000` (`0x11002000`, `status = "okay"`) | 実測済み |
| フレームバッファ | DTB に `simple-framebuffer` ノードは無く、`/firmware/coreboot` (`reg = 0xFFED9000`) の **coreboot Table (`LBIO`, `LB_TAG_FORWARD=0x11`, `LB_TAG_FRAMEBUFFER=0x12`)** を実測確認。`physical_address = 0`（Depthcharge 退出時に SimpleFB 未引き継ぎ）かつ MT8183 表示制御レジスタは NDA 非公開のため、クリーンルーム方針に従い内蔵 LCD の自力駆動は見送り | 実測確定（SimpleFB 不在・内蔵 LCD 見送り） |
| LCD パネル向き | `/soc/dsi@14014000/panel@0` (`compatible = "boe,tv101wum-nl6"`, **`rotation = 270`**)。`simplefb.c` に 0/90/180/270° 回転描画を実装済み（SimpleFB が渡される環境向け） | 実測済み・実装済み（実機では SimpleFB 不在） |
| initrd (`/chosen`) | Depthcharge FIT `ramdisk-1`（`vm_map_ram` WB マップ） | QEMU 検証済み |
| USB xHCI + 内蔵ハブ + キーボード | `/soc/usb@11201000/xhci@11200000` (`mediatek,mt8183-xhci`, `0x11200000`, `dma-coherent` 無し → `DC CVAC`/`DC CIVAC` 必須)。Root Port 1 に内蔵 **Genesys Logic USB 2.0 HS ハブ (`05e3:0610`)** があり、配下 `1-1.1` に着脱式キーボード **`Google Inc. Hammer` (`18d1:503c`, Full-Speed 複合 HID, EP 2)**、`1-1.2` に USB-C ポートが接続。`xhci.c` は最大 2 段ハブ（TT / Route String 対応）＋複合 HID Boot Keyboard 対応 | **実機認識・EP0 `GET_REPORT` 成功 (`slot 2, ep 2, port 1.1`)**・Interrupt IN (`ep=5`) 継続調査中 |
| USB 仮想シリアルコンソール (`CDC-ACM`) | 外付け USB-C ハブ経由で接続したマイコンを USB-IF CDC-ACM (`Class 0x02/0x02` + Data `0x0A`, Bulk IN/OUT) として認識し、リアルタイムの入出力コンソール化 | **実機稼働確認済み（`nish>` 対話起動成功）** |
| eMMC / Wi-Fi / PMIC RTC / 音声 | 実測構成: eMMC `mtk-msdc 0x11230000`・Wi-Fi `ath10k` (`0x11240000` SDIO)・PMIC/RTC `mt6358`・CrOS EC `11012000.spi`。いずれも未対応（今後の課題） | 未着手 |

---

## 4. 実機ブリングアップ実測ログ・ハマりどころ（時系列メモ）

実機 `google,krane-sku176`（CT-X636F）での立ち上げ中に判明した挙動・罠・解決策の記録。クリーンルーム開発の方針に従い、すべて実機の `cbmem`・`/proc/iomem`・`/sys/firmware/fdt`・`/sys/fs/pstore/console-ramoops-0` の実測のみに基づく。

### USB 起動ディスク作成・Windows/ChromeOS 受け渡しの罠

- **Rufus は ChromeOS 専用 GPT を弾く**: `krane-usb.img` には PC/UEFI ブート領域が無いため、Rufus は「非対応のイメージです」と拒否する。Windows GUI なら **balenaEtcher** / **Win32 Disk Imager** / **Raspberry Pi Imager**（カスタムイメージ）を使うか、ChromeOS 開発シェルで直接 `dd` する。
- **小容量 GPT イメージを大容量 USB へ `dd` すると Windows が `RAW` 扱いする**: バックアップ GPT が USB 実容量の末尾とズレるため。Chromebook 側で 1 回だけ `cgpt repair /dev/sda && cgpt boot -p /dev/sda` を実行すると Windows でも GPT パーティションが見えるようになる。
- **`cgpt add -t data` は Linux 用 GUID (`0FC63DAF-...`) になる**: Windows はドライブ文字を割り当てない。Windows と ChromeOS の両方でマウントする受け渡しパーティションには Microsoft Basic Data GUID (`EBD0A0A2-B9E5-4433-87C0-68B6B72699C7`) を使う（`make_krane_usb.sh` へ反映済み）。
- **VT2 黒画面では USB 自動マウントが走らない**: ChromeOS の GUI ログイン前は `/media/removable/` に現れないため、`mkdir -p /tmp/u && mount /dev/sda3 /tmp/u` のように手動マウントする。
- **着脱式キーボード (`Hammer`) からの EC リセットは効かない**: `Hammer` は USB HID 接続のため、キーボード上段の更新キー `↻`＋電源ボタン等はハードリセットとして効かない。本体側面の物理ボタン（音量上＋電源、または電源 10 秒長押し）を使う。

### `cbmem` 実測で判明した Depthcharge / coreboot の実態

- **`/dev/mem` は `read` 不可 (`Bad address`) だが `cbmem -r <ID>` で生ダンプ可能**: `cbmem -l` の `COREBOOT` ID (`43425442`) に対し `cbmem -r 43425442 | head -c 896 | od -tx4 -Ax` で `0xffed9000` の全内容を確認できた。
- **`LB_TAG_FRAMEBUFFER` (`0x12`) の `physical_address` は `0`！**:
  - 実測ダンプ（オフセット `0x130`）: `tag=0x12, size=0x28, pa=0x0000000000000000, 1200x1920, stride=4800, bpp=32, rpos=16, gpos=8, bpos=0, orientation=2`。
  - `krane` の coreboot/Depthcharge は OS へ引き継ぐ標準 SimpleFB の物理アドレスを渡さない。
- **Depthcharge のメモリ配置と退出手順 (`cbmem -c` / `cbmem -2`)**:
  - `ramstage`: `BOE TV101WUM-NL6 (1200x1920@60Hz)` 初期化、`[SSUSB] u3phy_ports_enable u2p:1, u3p:0`、`phy power-on done.`。
  - Depthcharge 本体: `0x80000000..0x811809c0`（18.3 MiB、BL31 が `SPSR=0x8` の EL2 で起動）。
  - 退出直前: `vboot_draw_screen: screen=0x0`（黒画面描画）→ `Shutting down all USB controllers.` → `Relocating kernel-1 to 0x42000000` → `jumping to kernel`。
  - `0x80000000..0x81180000` 全域へ 1 MiB 単位の NC 識別カラー帯を書き込んでも LCD は反応せず、Depthcharge 退出時に表示／バックライトが消灯しているか、別領域を使用していることが分かった。

### 実機 MT8183 での KosabaOS 初起動達成（2026-12-30）

- **シリアル無し・画面無しでの永続ログ回収 (`ramoops:console` + PSCI)**:
  - `/proc/iomem` 実測: `ffedb000-fff1afff dmesg(0/1)`、`fff1b000-fff5afff dmesg(1/1)`、**`fff5b000-fff9afff ramoops:console`**、`fff9b000-fffbafff ftrace`、`fffbb000-fffdafff pmsg`。
  - `0xfff5b000` へ `DBGC` (`0x43474244`) ヘッダ付きで `uart_putc()` 全文を書き出し（`board_vm_hook()` で MMU 有効化前に NC マップ）、ARM PSCI v1.0 `SYSTEM_RESET` (`0x84000009` via `smc #0`) でウォーム再起動することで、ChromeOS 側の `/sys/fs/pstore/console-ramoops-0` と `cbmem -2` から完全な実機ログを回収できた（※ 電源 10 秒長押しのコールドブートでは DRAM が消えるため残らない）。
- **実機 Cortex-A53 上で確認できた起動パス**:
  - `boot: EL2 -> EL1`、`dtb: 0x5f800000 (MediaTek krane sku176 board)`、`dtb: memory 0x40000000 size 0x14600000`、`dtb: gic 0x0c000000 / 0x0c100000`、`dtb: psci smc`、`page: pool total 24576, free 24576`、`vm: ARMv8 39-bit paging on (identity map)`、および TF-A BL31 経由の `PSCI SYSTEM_RESET` 完走。
- **Ubuntu `aarch64-linux-gnu-gcc` 既定 PIE の罠**:
  - `-no-pie` だけでは `static const char *const[]` が `.data.rel.ro` に置かれ `kernel.ld` から漏れる。`build-arm64.sh` へ `-fno-pie`、`kernel.ld` へ `*(.data.rel.ro*)` を追加して解消。
- **実機 MT8183 xHCI (`0x11200000`) → 内蔵ハブ (`05e3:0610`) → 着脱式キーボード (`Google Inc. Hammer`, `18d1:503c`) 認識成功（2026-12-30）**:
  - `xhci: mmio 0x11200000 ports=1 slots=15 csz=32` でコントローラ初期化 (`halt` / `HCRST` / `RS=1`) が正常応答。
  - `HCRST` 後に `PORTSC.PP = 0` (`psc=0x1c0`) になるため `PORTSC_PP (1<<9)` を立てたところ、`psc=0x202e1` → リセット後 `psc=0xe03`（High-Speed 480 Mbps）→ `Enable Slot (slot=1)` まで成功。
  - リセット直後の `Address Device` で `CC=4 (USB Transaction Error)` が出たため USB 2.0 §7.1.7.3 `T_RSTRCY` 待ち (50ms) と DMA 4KB 整列を入れたところ、内蔵 Genesys Logic USB 2.0 ハブ (`05e3:0610`, `cls=9`, `nports=4`, `ep=1`, `ttt=3`) の列挙・構成・配下ポート 1 の `Address Device (slot=2)` を通過。
  - さらに USB 2.0 §9.2.6.3 の `SetAddress()` 後回復待ち (`15ms`) を追加したところ、**複合 USB HID キーボード `Google Inc. Hammer` (`18d1:503c`, Full-Speed `st=0x0103`) を完全認識し、`xhci: usb hid keyboard ready (slot 2, ep 2, port 1.1)` (`xhci_kbd_present=1`) に到達！**（仕様書＋QEMU＋実機実測のみの完全クリーンルーム実装で実機 xHCI＋HS ハブ TT＋複合 HID キーボードまで開通）
  - 認識直後の初回キーテストで `keys=0` となった原因として、ハブのポート 1 検出直後に `kbd_queue_trb()` を投入していたため、後続ポート (`p=2..4`) の制御転送待ちループが `slot=2` の初回 Interrupt IN 完了イベントを Event Ring から読み捨ててしまい、TRB 残数が 0 になる不具合を発見。全ポート列挙完了後に TRB 投入するよう修正＋`k->mps` 長指定＋生 HID レポートダンプを追加。
  - さらに実機ダンプで `xhci: hid if=0 mps=9 ival=16 sp=0 si=6`（`Hammer` は 9 バイトパケット・`SET_PROTOCOL(Boot)` 成功・`SET_IDLE` は `CC=6 STALL` で EP0 が Halted になる）および `slot=2 sstate=3 addr=2 ep=5 epst=1 (Running)` を確認。`SET_IDLE` 送出を省き EP0 を健全に保った。
  - **キー押下時のみ暗転ハングする現象と GICv3 初期化の修正**: 無操作時は毎回 PSCI で自動再起動するのに、`Hammer` で `a` を 1 回押したときだけ暗転ハングする再現性の高い症状を観測。`trap.c` の `gicv3_init()` がファームウェア (Depthcharge) 起動時に有効のまま残された SPI (`GICD_ICENABLER`) や SGI/PPI (`GICR_ICENABLER0`) の Enable / Pending / Active をクリアせずに GICv3 と `DAIF.I` を有効化しており、`trap_irq_handler()` も想定外レベルトリガ IRQ をマスクせず EOI していたため、キー押下由来の割り込みで無限 IRQ 嵐になりうる問題を発見。ARM GICv3 §12.9 に従い初期化時に全 SPI・全 SGI/PPI を一旦無効化／クリアして PPI 30 のみ有効化し、想定外 IRQ 受信時も該当ビットをマスクするよう修正（併せて `xhci.c` で `IMAN.IP`・`USBSTS.EINT` も初期化時にクリア）。**実機にて `a`・`b`・`c` 押下後もハングせず自動再起動・`xhci-diag: get_report rc=0` 成功を確認！**
  - **内蔵 LCD 公開仕様の調査結果（クリーンルーム判断）**: MediaTek MT8183（および IoT 兄弟チップ MT8385 / Genio 500、関連世代 MT8173 / MT8365 / MT8195）の公式公開データシートにはピン配置・電気特性のみで、表示パイプライン (`MMSYS` / `DISP_OVL` / `DISP_RDMA` / `MIPI DSI` / `DISP_PWM`) のレジスタ仕様および `BOE TV101WUM-NL6` のベンダー固有 DCS 初期化列はいずれも NDA 非公開であることを確認。`doc/clean-room.md` に従い内蔵 LCD の自力駆動は見送り、公開仕様のみで完結する USB (xHCI / HID / 将来的な USB CDC-ACM・CDC-ECM) と `ramoops` を正とする。
  - **HID `GET_REPORT` フォールバック＋`ISP` ビット追加**: 実機で `ep=5` Interrupt IN の `trdp` が進まない一方、EP0 の `HID GET_REPORT` (`HID 1.11 §7.2.1`) は `rc=0` で成功したため、Interrupt IN TRB へ `TRB_CTRL_ISP` を追加しつつ、Interrupt IN 未着時は 25ms 間隔で `GET_REPORT` をポーリングして生 9 バイト変化 (`xhci: gr raw=...`) とキーデコードを行うフォールバックを実装（実機では `gr=320/0` で全 320 回エラー 0 だが全 0 を返すことを確認。74B HID レポート記述子実測により Report ID 無し・Byte 0..7 標準 Boot Keyboard＋Byte 8 Vendor キーと確定）。
  - **2 段ハブ対応＋USB-IF CDC-ACM 仮想シリアルコンソール実装と実機 `nish>` 起動達成（2026-12-31）**: 外付け USB-C ハブ（`1a86:8095`）経由で USB CDC-ACM 対応マイコンを接続し、USB-IF CDC-ACM でシリアル接続できるようにするため、`xhci.c` へ多段ハブ（Intel xHCI 1.2 §6.2.2 Route String / TT 継承、最大 2 段）と USB CDC 1.2 / PSTN 1.2 (`SET_LINE_CODING` / `SET_CONTROL_LINE_STATE` + Bulk IN/OUT) ドライバを追加（※接続するマイコンの機種は USB CDC-ACM 準拠であれば問わないため、本ドキュメントでは特段の指示が無い限り特定機種名を記載しない）。CDC-ACM 検出時は `ramoops` の初期ログを全量流したうえで PSCI 再起動せず通常起動へ進む構成とし、**実機 IdeaPad Duet (MT8183) 上で `[kernel] starting sbin/getty` → `[fat] /mnt/sd mounted` → `Nish, the KosabaOS shell.` → `nish>` プロンプトのリアルタイム起動・対話動作を達成した！**
  - **ボード調査用対話モニタ (`kernel/boards/krane/diag.c`)＋Wi-Fi 経由ファイル転送 (`~put` / `~get`・`tools/image/krane-xfer.py`) 追加**: 共通層を触らず `uart.c` の行頭 `~` エスケープから呼べる調査コマンド群（`~help` / `~cpu` / `~mem` / `~dtb [filter]` / `~gic` / `~xhci` / `~usb` / `~kbd [proto1]` / `~peek <hex> [n]` / `~put <path> [x]` / `~get <path>` / `~reboot` / `~mon`）を追加（QEMU で全コマンド＋256 値バイナリ往復 `put`/`get` CRC32 一致を検証済み）。`nish>` から再起動なしで実機の DTB・GICv3・xHCI・Hammer `ep=5`・coreboot LBIO 表をリアルタイム調査でき、C ソースや ELF 実行ファイルの送受信や `~reboot` 一発での ChromeOS 復帰も行える。

### 実機ブート達成までの道のり（ダイジェスト）

実機到着から `nish>` が対話起動するまでの流れを時系列で整理すると以下の通り（すべて公開仕様と実機実測のみのクリーンルーム開発で完走）：

1. **実機準備・実測採取**: タブレット型特有の物理ボタン操作（音量上下同時押し＋電源）で Developer Mode へ移行し、`dev_boot_usb=1` 有効化と `/sys/firmware/fdt`・`lsusb`・`dmesg`・`cbmem`・`/proc/iomem` を採取。
2. **USB 起動イメージ運用の確立**: ChromeOS 専用 GPT＋受け渡し用 FAT32 の 2 パーティション構成・`cgpt repair`・Microsoft Basic Data GUID 化・`update.sh` / `kflash.sh` による 1 行更新フローを整備。
3. **画面出力の切り分けとクリーンルーム判断**: `cbmem` 実測で `LB_TAG_FRAMEBUFFER.physical_address == 0` を確認し、Depthcharge 領域への色帯描画でも反応無し。公開データシート調査により MT8183 表示制御レジスタおよびパネル初期化列が NDA 非公開と確定したため、内蔵 LCD の自力駆動は見送り。
4. **`ramoops` + PSCI による実機初起動**: シリアル無し・画面無しの制約を `ramoops:console` (`0xfff5b000`) への永続ログ出力＋ARM PSCI `SYSTEM_RESET` 自動再起動で突破。Ubuntu GCC 既定 PIE の罠（`-fno-pie` + `.data.rel.ro`）も解消し、実機 MT8183 上で `EL2 -> EL1`・39-bit MMU・GICv3・PSCI までの初起動に成功。
5. **xHCI＋内蔵ハブ＋キーボードの段階的開通と GICv3 修正**: `PORTSC.PP` 給電投入 → `T_RSTRCY` 待ち＋DMA 4KB 整列 → 内蔵ハブ (`05e3:0610`) → `SetAddress()` 回復待ち → `Hammer` (`18d1:503c`) 認識成功。続けて Event Ring 読み捨て・`SET_IDLE` STALL・キー押下時暗転ハングの原因だった GICv3 残存 SPI/PPI 未クリア（`trap.c`）を順に解消。
6. **マイコン経由の USB シリアル接続で `nish>` 到達**: 2 段ハブ対応＋USB-IF CDC-ACM（Bulk IN/OUT）を実装し、外付け USB-C ハブに繋いだマイコンでシリアル接続できるようにしたことで、実機 MT8183 上の KosabaOS が `getty` → `/mnt/sd` マウント → `nish>` シェルまで到達し、リアルタイムに対話できる状態に到達した。
- **調査中: Depthcharge 再生成 DTB (90,534B → 85,082B) での `xhci`・`/chosen` 未検出**:
  - 同じ DTB 上で `ramoops`・`coreboot`・`/memory`・`gic`・`/psci` は読めているが、構造ブロック `sz_s = 0xEA5C` の途中 `stop ≈ 0x7xxx` で `tok = 0x00000000` に到達していることが判明。引き続き確認中。

---

## 5. クリーンルーム開発における参照仕様・実測情報一覧

`kernel/boards/krane/` および `tools/image/make_krane_*` の設計・実装は [`doc/clean-room.md`](../clean-room.md) に従い、以下の**公開仕様**・**実機実測値**・**ブラックボックス検証**のみを根拠としている（Linux / BSD / U-Boot / coreboot / Depthcharge 等の既存ドライバソースは参照しない）。

### 5.1 参照した公開仕様書

| 対象領域 | 公開仕様・ドキュメント | 主な適用箇所 |
|---|---|---|
| CPU / MMU / キャッシュ / タイマ | ARMv8-A Architecture Reference Manual (ARM DDI 0487) | `start.S`（EL2→EL1 降格）、`vm.c`（VMSAv8-64 39-bit ページング）、`xhci.c`（`DC CVAC`/`DC CIVAC`・`DSB SY`）、Generic Timer (`CNTPCT_EL0`) |
| 割り込みコントローラ | ARM GICv3/v4 Architecture Specification (ARM IHI 0069) | `trap.c`（GICD / GICR / ICC システムレジスタ初期化・PPI 30） |
| 電源・SMP・リセット | ARM Power State Coordination Interface (PSCI) v1.0 (ARM DEN 0022D) | `smp.c`（`CPU_ON` `0xC4000003`）、`boot.c`（`SYSTEM_RESET` `0x84000009`） |
| 起動プロトコル | Linux ARM64 Boot Protocol（公開文書 `booting.rst`） | `start.S`（64B ARM64 Image ヘッダ `ARM\x64`・`x0 = DTB`） |
| デバイスツリー / FIT | Devicetree Specification v0.4 / U-Boot FIT 公開仕様 | `fdt.c`・`boot.c`・`make_krane_fit.py`（FDT 構造・`simple-framebuffer`・`panel-common` `rotation`・FIT 構造） |
| ファームウェア引き継ぎ表 | coreboot Table 公開仕様（`LBIO` / `LB_TAG_FORWARD=0x11` / `LB_TAG_FRAMEBUFFER=0x12`） | `boot.c`（`parse_coreboot_fb`） |
| 永続ログ領域 | Linux pstore / ramoops 公開 ABI（`ramoops.rst`、`DBGC` ヘッダ） | `boot.c`・`uart.c`（`ramoops:console` 書き出し） |
| USB ホストコントローラ | Intel eXtensible Host Controller Interface (xHCI) Specification Rev 1.2 | `xhci.c`（§4.2 初期化、§4.5–4.6 リング・コマンド、§4.19.4 / §5.4.8 `PORTSC.PP`・ポートリセット、§5.3–5.5 レジスタ、§6.1–6.4 コンテキスト・TRB） |
| USB バス・ハブ | Universal Serial Bus Specification Rev 2.0 | `xhci.c`（§7.1.7 給電安定待ち、§9.3–9.6 標準記述子・リクエスト、§11.23–11.24 多段ハブ制御） |
| USB HID キーボード | USB Device Class Definition for HID v1.11 / HID Usage Tables v1.12 | `xhci.c`（§7.2.1 `GET_REPORT`、§7.2.5 `SET_PROTOCOL`、Appendix B.1 8B Boot Keyboard レポート、§10 Page `0x07` キー配列） |
| USB 仮想シリアル | USB Class Definitions for Communication Devices (CDC) Rev 1.2 / PSTN Subclass Rev 1.2 | `xhci.c`（Comm `0x02/0x02`・Data `0x0A` Bulk IN/OUT、`SET_LINE_CODING` `0x20`・`SET_CONTROL_LINE_STATE` `0x22`） |
| コンソールファイル転送 | RFC 4648 §4 (Base64) / IEEE 802.3 CRC32 | `diag.c`・`krane-xfer.py`（`~put` / `~get` 符号化・整合性検証） |
| PCIe 設定空間（QEMU 検証用） | PCI Local Bus Specification Rev 3.0 / PCIe Base Specification §7.2.2 (ECAM) | `xhci.c`（QEMU `qemu-xhci` 検証パス） |
| シリアル（参考・QEMU 用） | NS16550A データシート / ARM PrimeCell PL011 TRM (ARM DDI 0183G) | `uart.c` |
| ファイルシステム（USB 受け渡し） | Microsoft FAT32 File System Specification (`fatgen103`) | `make_krane_usb.sh`（P2 `KOSABA_XFER` 64 MiB FAT32 生成） |

### 5.2 実機から採取した実測情報（`google,krane-sku176` / CT-X636F）

- `/sys/firmware/fdt`（DTB バイナリ実測：メモリ範囲・GICv3・PSCI・`xhci@11200000`・`boe,tv101wum-nl6` `rotation=270`・`/firmware/coreboot`・`/reserved-memory/ramoops`）
- `lsusb`・`dmesg`（内蔵 Genesys Logic USB 2.0 ハブ `05e3:0610`・着脱式キーボード `Google Inc. Hammer` `18d1:503c`）
- `cbmem -l`・`cbmem -c`・`cbmem -2`・`cbmem -r 43425442`（CBMEM 配置、`LB_TAG_FRAMEBUFFER.pa = 0`、Depthcharge FIT ロード挙動）
- `/proc/iomem`・`/sys/fs/pstore/console-ramoops-0`（`ramoops:console` 実アドレス `0xfff5b000` および KosabaOS 実機ブートログ）

### 5.3 ブラックボックス検証相手

- QEMU `qemu-system-aarch64`（`-machine virt,gic-version=3`、`-device qemu-xhci`、`-device usb-hub`、`-device usb-kbd`）
- `fsck.vfat`（`make_krane_usb.sh` 生成 FAT32 の整合性検証）
- `vbutil_kernel` / `cgpt`（ChromeOS 署名・GPT 生成ツール）

---

## 6. 外部ブートシム・フレームバッファ引き継ぎ契約（`simple-framebuffer` 連携仕様）

Depthcharge が `LB_TAG_FRAMEBUFFER.physical_address = 0` を渡す制約に対し、別プロジェクトのブートシム（例：外部チェーンローダ／FB 初期化シム）から標準の DTB `simple-framebuffer` を経由して KosabaOS (`build/krane/kernel.bin`) を起動するための境界仕様。KosabaOS 側は公開仕様の Linux ARM64 Boot Protocol と Devicetree `simple-framebuffer` のみを受け取る。

### 6.1 `kernel.bin` のリンク・配置・起動前提

- **リンクアドレスと自己リロケーション**（`kernel/boards/krane/kernel.ld` / `start.S` / `board.h`）:
  - 固定アドレス **`0x42000000`** でリンク（`-fno-pie`、アイデンティティマップ前提）。
  - ただし `start.S` が先頭で位置独立な自己リロケーションを行うため、別物理アドレスに配置したままオフセット `0` へジャンプしても自動で `0x42000000` へ移設して起動する（DTB が `[0x42000000, 0x44000000)` と重なっていた場合も自動で `0x49E00000` へ退避）。
  - **カーネル占有 RAM 範囲**:
    - `0x40000000` 〜 `0x417FFFFF`（24 MiB）：ユーザー VA 空間（物理はプールから割当）
    - `0x42000000` 〜 `0x43FFFFFF`（32 MiB）：カーネル像（`.text`〜`.bss`・カーネルスタック 32KB・トラップスタック 16KB・RAM FS 8MB を含む、`__bss_end <= 0x44000000`）
    - `0x44000000` 〜 `0x49FFFFFF`（96 MiB）：ページプール
    - `0x4A000000` 〜 `0x4FFFFFFF`：initrd 退避先（`/chosen` の `linux,initrd-*` がページプールと重なった場合のみ退避）
- **ARM64 Linux Image ヘッダ**:
  - 先頭 64 バイトに標準ヘッダを保持（`+0x00: b _start_entry`, `+0x08: text_offset = 0x02000000`, `+0x10: __image_size`, `+0x18: flags = 2`, `+0x38: "ARM\x64"` = `0x644D5241`）。先頭オフセット `0` へそのままジャンプしてよい。
- **エントリ時の CPU 状態**:
  - `x0` = DTB 物理アドレス（`x1..x3` は 0 推奨）。
  - 例外レベルは **EL2 / EL1 のどちらでも可**（EL2 なら `start.S` が `HCR_EL2` / `CNTHCTL_EL2` / `ICC_SRE_EL2` を整えて EL1h へ降格）。
  - MMU オフ・キャッシュクリーン済み・DAIF マスク済み（Linux ARM64 Boot Protocol 準拠）。

### 6.2 `simple-framebuffer` ノード仕様（KosabaOS 受け入れ条件）

`kernel/boards/krane/boot.c` は以下のプロパティを持つ `simple-framebuffer` ノードを最優先で検出し、`vm_map_fb()` で **2 MiB 単位の Normal Non-Cacheable** としてマップする：

- `compatible = "simple-framebuffer";`
- `reg = <0x0 FB_PA 0x0 FB_SIZE>;`（`FB_SIZE >= stride * height`、2 MiB 境界整列推奨）
- `width = <1200>;` / `height = <1920>;` / `stride = <4800>;`（縦長パネルのまま渡せば、KosabaOS がパネルの `rotation = <270>` を読んで自動回転描画する）
- `format = "x8r8g8b8";`（`"a8r8g8b8"` / `"x8b8g8r8"` / `"a8b8g8r8"` / `"r5g6b5"` にも対応）

### 6.3 現行 FIT (`.its`)・署名手順との整合

- `tools/image/make_krane_fit.py` が `mkimage` 不要で `krane.itb` と `krane.its` を生成する（`kernel-1` は `load = <0x42000000>` / `entry = <0x42000000>` / `compression = "none"`、`ramdisk-1` は `rootfs.img`、`fdt-1` は `mt8183-kukui-krane-minimal.dtb` または `--dtb` 指定の `krane.dtb`）。
- ChromeOS 署名は `vbutil_kernel --pack krane.kpart --keyblock ... --signprivate ... --version 1 --vmlinuz krane.itb --bootloader bootloader.bin --config kcmdline --arch arm`（`bootloader.bin` = 512B ゼロ埋め、`kcmdline` = `console=ttyS0,115200n8 earlycon=uart8250,mmio32,0x11002000`）。
- シム併用時はシム側に結合用 `.its` テンプレートを置き、`kernel-1` をシム＋`kernel.bin`（または別イメージ渡し）にして同じ `vbutil_kernel` 手順で署名できる。

### 6.4 実機デバッグ手段と `/memory`・`/reserved-memory` 実測マップ

- **デバッグ手段**:
  - MT8183 UART0 (`0x11002000`) は未接続（クロック停止によるハングの恐れがあるため無条件アクセスは非推奨）。
  - シム単体（Phase 1 等）の進捗確認には **`ramoops:console`（物理 `0xFFF5B000`・256 KiB、先頭 12B `"DBGC"` ヘッダ）＋ PSCI `SYSTEM_RESET` (`0x84000009` via `smc #0`)** がそのまま使える（ChromeOS 側の `/sys/fs/pstore/console-ramoops-0` で回収）。
  - KosabaOS 起動後は USB CDC-ACM リアルタイムコンソールと `~mem` / `~dtb` / `~peek` / `~reboot` モニタで対話確認できる。
- **実機 `/sys/firmware/fdt` および `cbmem -c` 実測メモリマップ（4 GiB）**:

| 物理アドレス範囲 | サイズ | 用途・出所 |
|---|---|---|
| `0x040000000` 〜 `0x049FFFFFF` | 160 MiB | KosabaOS ユーザー VA / カーネル (`0x42000000..0x43FFFFFF`) / ページプール (`0x44000000..0x49FFFFFF`) |
| `0x04A000000` 〜 `0x04FFFFFFF` | 96 MiB | KosabaOS initrd 退避先（必要時） |
| `0x050000000` 〜 `0x0528FFFFF` | 41 MiB | `/reserved-memory/memory@50000000`（SCP `shared-dma-pool`, `no-map`） |
| `0x054600000` 〜 `0x05465FFFF` | 384 KiB | TF-A **BL31**（`/memory` からも除外） |
| `0x05F800000` 付近 | 約 85 KiB | Depthcharge 展開 DTB |
| `0x080000000` 〜 `0x0811809BF` | 18.3 MiB | Depthcharge 本体（カーネル遷移後は解放可） |
| `0x0FFED9000` 〜 `0x0FFFFFFFF` | 約 1.15 MiB | coreboot Table (`0xFFED9000`)・`ramoops` (`0xFFEDB000 + 0x100000`, `console=0xFFF5B000`)・CBMEM |
| `0x100000000` 〜 `0x13FFFFFFF` | 1 GiB | 上位 RAM（4 GiB 超領域） |

- **フレームバッファ配置のおすすめ候補（2 MiB 整列・`1200×1920×4B ≈ 9.2 MiB` → 10〜16 MiB 確保）**:
  - **`0x60000000` 〜 `0x7E000000`**（例：`0x70000000`, サイズ `0x01000000` = 16 MiB）
  - または **`0xFC000000` 〜 `0xFE000000`**（例：`0xFD000000`, サイズ `0x01000000` = 16 MiB）
  - いずれも 32-bit DMA 範囲内（`< 4 GiB`）、全予約領域・KosabaOS 占有範囲と非重複であり、`vm_map_fb()`（`kernel/arch/arm64/vm.c`）が **2 MiB 単位の Normal Non-Cacheable ブロック**でそのままマップできる帯域（`l1_idx == 1` または `ramoops` と同じ `l1_idx == 3`）。
