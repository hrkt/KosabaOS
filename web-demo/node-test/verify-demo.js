// verify-demo.js -- デモ更新後の起動確認 (Node ヘッドレス)。
//
// demo/riscv64/kosabaos.elf を Wasm エミュレータで起動し、
//   - ブートログの version: 行が期待ハッシュと一致し、
//     ビルド番号 (コミット総数) が妥当な大きさ
//   - nils / に hello.txt と bin/ sbin/ test/ mnt/ tmp/ dev/ etc/ usr/ がある
//   - nils /bin に uname* / uux* / paint* がある (実行ビットの * 印)
//   - 素材がある場合 (VERIFY_MATERIALS に fnv / ikesu) は
//     fnv* / ikesu* と fnv hello.txt の既知値も見る
//     (素材不足で埋め込みプログラムが減っていないか)
//   - 裸の uname が同じバージョンを出す
//   - 裸の fnv hello.txt が既知の値を出す
//   - rootfs.img を SD 役で付け、nils /usr/bin に man* / wm* が
//     小文字で並び、man wm でページが出て、無い名前は
//     man: no manual entry になる
// を確認する。使い方: node verify-demo.js [期待ハッシュ]
const fs = require('fs');
const path = require('path');
const { WasmRiscv } = require('./pkg/riscv_emu_rust_wasm.js');

const expected = process.argv[2] || '';
const materials = (process.env.VERIFY_MATERIALS || '').split(',');
const elf = fs.readFileSync(
  path.join(__dirname, '..', 'demo', 'riscv64', 'kosabaos.elf'));
const riscv = WasmRiscv.new();
riscv.setup_program(new Uint8Array(elf));
// rootfs.img が SD 役 (index.html と同じ付け方)。
// 無ければ /usr と man の確認が FAIL になるのが正しい
const rootfsPath = path.join(__dirname, '..', 'demo', 'riscv64', 'rootfs.img');
if (fs.existsSync(rootfsPath)) {
  riscv.setup_filesystem(
    new Uint8Array(fs.readFileSync(rootfsPath)));
}

let out = '';
// 出力はバイト列で来る。man ページの日本語を照合できるよう
// UTF-8 として復号する (バイトごとに String.fromCharCode すると
// 日本語が化けて includes が一致しない。dc 同梱時の Pages
// デプロイ失敗の原因)。マルチバイト文字が drain の境界で
// 割れる場合に備え、stream 復号で途中状態を持ち越す
const decoder = new TextDecoder('utf-8');
// 入力もバイト列で渡す。charCodeAt をそのまま put_input へ
// 渡すと、日本語は下位8ビットだけになって化ける
// (locale 同梱時の wc -c 確認が落ちた原因)
const encoder = new TextEncoder();
function drain() {
  const bytes = [];
  for (;;) {
    const b = riscv.get_output();
    if (b === 0) break;
    bytes.push(b);
  }
  const s = decoder.decode(new Uint8Array(bytes), { stream: true });
  out += s;
  return s;
}
function prompts() {
  return (out.match(/nish> /g) || []).length;
}

// プロンプトが増えるまで (または条件を満たすまで) 回す
function runUntil(cond, deadlineMs) {
  const t0 = Date.now();
  while (Date.now() - t0 < deadlineMs) {
    riscv.run_cycles(1000000);
    drain();
    if (cond()) return true;
  }
  return cond();
}
function send(cmd) {
  const before = prompts();
  for (const b of encoder.encode(cmd + '\r')) riscv.put_input(b);
  // コマンド実行後の新しいプロンプトを待つ
  return runUntil(() => prompts() > before, 60000);
}
function sendRaw(text) {
  for (const b of encoder.encode(text)) riscv.put_input(b);
}
function waitFor(text, from, deadlineMs) {
  return runUntil(() => out.slice(from || 0).includes(text),
    deadlineMs || 60000);
}
// 一時ファイルの後片付け。RAM FS の枠は FS_MAX_FILES=128
// (2026-12-22 に 64 から拡張。埋め込みプログラムと
// ディレクトリで起動直後から 52 枠以上が埋まり、64 枠では
// 一時ファイルの残りが数枠しかなかった)。確認の
// 節をまたいで一時ファイルを溜めると、後の節のファイル作成が
// 静かに失敗して無関係な確認が落ちる (locale 同梱時は cp、
// 環境変数同梱時は envtest/envold の埋め込み追加で bc と
// 日本語ファイルの作成が落ち、Pages デプロイが止まった)。
// 一時ファイルを作る節は、節の終わりで自分の分を片付けること
function cleanupTmp(names) {
  send('rm -f ' + names);
}

const checks = [];
function check(name, ok, detail) {
  checks.push([name, ok]);
  console.log((ok ? 'ok   ' : 'FAIL ') + name +
    (detail ? ' -- ' + detail : ''));
}

// 起動: プロンプトまで待ってから打つ
// (getty が常駐ジョブの初期化を待つので、プロンプト自体が
// 起動完了の印になる。静かな起動 main 4133b62 以降、
// clock/vtcon/getty の開始行はコンソールに出ず dmesg 側に残る)
const booted = runUntil(() => prompts() >= 1, 120000);
check('boot to nish prompt', booted);
check('quiet boot (no resident start lines on console)',
  !out.includes('vtcon: start') && !out.includes('clock: start') &&
  !out.includes('getty: start'));

const vm = out.match(/version: KosabaOS (\S+)\+build\.(\d+|unknown) \(([0-9a-f]{7}(?:-dirty)?|unknown)\)/);
check('boot version line', !!vm, vm && vm[0]);
if (expected) {
  check('version matches main ' + expected,
    !!vm && vm[3] === expected, vm && vm[0]);
  // ビルド番号はコミット総数。浅いクローン (Actions の
  // checkout 既定は深さ1) で組むと build.1 になるので、
  // 妥当な大きさかも見る。下限は現行 (build.46x) より
  // 十分小さい 100 に置く (総数は増える一方なので、
  // ローカルの通常クローンでは誤判定しない)。
  // 汚れた木では expected が空になり、この確認自体をしない
  check('build number is sane (>= 100)',
    !!vm && /^\d+$/.test(vm[2]) && Number(vm[2]) >= 100,
    vm && vm[0]);
}
check('host bridge present',
  out.includes('bridge: host bridge present'));
// Goldfish RTC (0x101000) がホスト時刻を返すので、起動行に
// 現在の壁時計が出る。時刻そのものは実行時刻依存なので、
// 形式と年が実行年と合うことだけを見る (年境界の実行でも
// 落ちないよう前後1年を許す)
const wm = out.match(
  /time: wall clock (\d{4})-\d{2}-\d{2} \d{2}:\d{2}:\d{2} UTC/);
check('wall clock from Goldfish RTC',
  !!wm && Math.abs(Number(wm[1]) -
    new Date().getUTCFullYear()) <= 1,
  wm && wm[0]);
check('boot ASCII logo',
  out.includes('########  <o oooo ooooooooo   KosabaOS'));
check('bundled tools line',
  out.includes('echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir/chmod/basename/dirname/yes/pwd') &&
  out.includes('fgrep/kod/ktime/time/gzip/gunzip/zcat/diff/patch/tar/dc/bc/env/printenv') &&
  out.includes('tako + Microsoft BASIC'));

send('nils /');
for (const name of ['hello.txt', 'bin/', 'sbin/',
                    'test/', 'mnt/', 'tmp/', 'dev/', 'etc/', 'usr/']) {
  check('nils / has ' + name, out.includes(name));
}

send('nils /bin');
const binNames = ['uname*', 'uux*', 'paint*', 'sl*', 'LS*', 'xmas*'];
if (materials.includes('fnv')) binNames.push('fnv*');
if (materials.includes('ikesu')) binNames.push('ikesu*');
for (const name of binNames) {
  check('nils /bin has ' + name, out.includes(name));
}

send('uname');
const um = out.match(/KosabaOS [0-9][0-9A-Za-z.+-]* \((?:[0-9a-f]{7}(?:-dirty)?|unknown)\)\r?\n/g);
check('uname output', !!um && um.length >= 1,
  um && um[um.length - 1].trim());
if (expected) {
  check('uname matches main ' + expected,
    !!um && um[um.length - 1].includes(expected));
}

if (materials.includes('fnv')) {
  send('fnv hello.txt');
  check('fnv hello.txt',
    out.includes('fnv=fd855bfc24090793 size=82 hello.txt'));
}

send('nils /usr/bin');
const usrBinNames = ['man*', 'wm*'];
if (materials.includes('iwac')) {
  usrBinNames.push('iwac*', 'wc*', 'cat*', 'head*', 'tail*', 'ls*',
    'echo*', 'tee*', 'tr*', 'cut*', 'uniq*', 'true*', 'false*',
    'fgrep*', 'od*', 'kod*', 'kill*', 'ktime*', 'time*',
    'cp*', 'mv*', 'rm*', 'mkdir*', 'rmdir*', 'chmod*', 'basename*',
    'dirname*', 'yes*', 'pwd*', 'gzip*', 'gunzip*', 'zcat*',
    'diff*', 'patch*', 'tar*', 'dc*', 'bc*', 'env*', 'printenv*');
}
if (materials.includes('tako')) {
  usrBinNames.push('tako*');
}
for (const name of usrBinNames) {
  check('nils /usr/bin has ' + name, out.includes(name));
}

if (materials.includes('iwac')) {
  send('wc hello.txt');
  check('wc hello.txt', /2\s+14\s+82\s+hello\.txt/.test(out));
  send('ls /usr/share/licenses');
  for (const name of ['wc.txt', 'cat.txt', 'head.txt', 'tail.txt', 'ls.txt']) {
    check('ls /usr/share/licenses has ' + name, out.includes(name));
  }
  send('head -n 6 /usr/share/licenses/wc.txt');
  check('license text visible',
    out.includes('Copyright') && out.includes('OpenBSD'));
  send('cat hello.txt | wc');
  check('cat hello.txt | wc (pipe)',
    /2\s+14\s+82/.test(out));
  send('/usr/bin/ls /');
  check('/usr/bin/ls /', out.includes('hello.txt'));
  send('ls / | wc -l');
  check('ls / | wc -l',
    /\b9\b/.test(out));
  const pipeMark = out.length;
  send('ls | wc');
  check('ls | wc without job done lines',
    !out.slice(pipeMark).includes('job: done'));
  send('echo hello | tr a-z A-Z');
  check('echo hello | tr a-z A-Z',
    out.slice(pipeMark).includes('HELLO'));
  const fgrepMark = out.length;
  send('ls /usr/bin | fgrep grep');
  check('ls /usr/bin | fgrep grep',
    out.slice(fgrepMark).includes('fgrep'));
  send('man fgrep');
  check('man fgrep page',
    out.slice(fgrepMark).includes('fgrep -'));
  const odMark = out.length;
  send('echo AB | od -A x -t x1');
  check('echo AB | od -A x -t x1',
    /41\s+42\s+0a/.test(out.slice(odMark)));
  send('echo AB | kod -A x -t x1');
  check('echo AB | kod -A x -t x1',
    out.slice(odMark).includes('41 42 0a'));
  send('man od');
  check('man od page',
    out.slice(odMark).includes('od -'));
  send('man kod');
  check('man kod page',
    out.slice(odMark).includes('kod -'));
  const killMark = out.length;
  send('kill -l');
  check('kill -l',
    out.slice(killMark).includes('INT KILL TERM'));
  send('man kill');
  check('man kill page',
    out.slice(killMark).includes('kill -'));
  const ktimeMark = out.length;
  send('ktime -p echo ktime-ok');
  check('ktime -p echo',
    out.slice(ktimeMark).includes('ktime-ok') &&
    /real [0-9]+\.[0-9][0-9]/.test(out.slice(ktimeMark)) &&
    out.slice(ktimeMark).includes('user 0.00') &&
    out.slice(ktimeMark).includes('sys 0.00'));
  send('time echo time-ok');
  check('time alias echo',
    out.slice(ktimeMark).includes('time-ok') &&
    /[0-9]+\.[0-9][0-9] real\s+0\.00 user\s+0\.00 sys/.test(out.slice(ktimeMark)));
  send('man ktime');
  check('man ktime page',
    out.slice(ktimeMark).includes('ktime -'));
  send('man time');
  check('man time page',
    out.slice(ktimeMark).includes('time -'));
  const gunzipMark = out.length;
  send('gzip -c hello.txt > /tmp/hello.gz');
  send('zcat /tmp/hello.gz | wc');
  check('gzip then zcat | wc',
    out.slice(gunzipMark).includes('82'));
  send('man gzip');
  check('man gzip page',
    out.slice(gunzipMark).includes('gzip -'));
  send('man gunzip');
  check('man gunzip page',
    out.slice(gunzipMark).includes('gunzip -'));
  send('man zcat');
  check('man zcat page',
    out.slice(gunzipMark).includes('zcat -'));
  send('man deflate');
  check('man deflate page',
    out.slice(gunzipMark).includes('deflate_deflate'));
  cleanupTmp('/tmp/hello.gz');
  const diffMark = out.length;
  send('echo alpha > /tmp/diff-a.txt');
  send('echo beta >> /tmp/diff-a.txt');
  send('echo alpha > /tmp/diff-b.txt');
  send('echo BETA >> /tmp/diff-b.txt');
  send('diff /tmp/diff-a.txt /tmp/diff-b.txt');
  check('diff normal',
    out.slice(diffMark).includes('2c2') &&
    out.slice(diffMark).includes('< beta') &&
    out.slice(diffMark).includes('> BETA'));
  send('diff -u /tmp/diff-a.txt /tmp/diff-b.txt');
  check('diff unified',
    out.slice(diffMark).includes('@@ -1,2 +1,2 @@') &&
    out.slice(diffMark).includes('-beta') &&
    out.slice(diffMark).includes('+BETA'));
  send('man diff');
  check('man diff page',
    out.slice(diffMark).includes('diff -'));
  send('man diffseq');
  check('man diffseq page',
    out.slice(diffMark).includes('diffseq_work_words'));
  const patchMark = out.length;
  send('diff -u /tmp/diff-a.txt /tmp/diff-b.txt > /tmp/change.patch');
  send('patch /tmp/diff-a.txt < /tmp/change.patch');
  send('cat /tmp/diff-a.txt');
  check('patch applies diff output',
    out.slice(patchMark).includes('patching file') &&
    out.slice(patchMark).includes('BETA'));
  send('patch -R /tmp/diff-a.txt < /tmp/change.patch');
  send('cat /tmp/diff-a.txt');
  check('patch reverse',
    out.slice(patchMark).includes('beta'));
  send('man patch');
  check('man patch page',
    out.slice(patchMark).includes('patch -'));
  send('man patchcore');
  check('man patchcore page',
    out.slice(patchMark).includes('patch_parse'));
  cleanupTmp('/tmp/diff-a.txt /tmp/diff-b.txt /tmp/change.patch');
  const tarMark = out.length;
  send('mkdir /tmp/tarsrc');
  send('echo tar-alpha > /tmp/tarsrc/a.txt');
  send('echo tar-beta > /tmp/tarsrc/b.txt');
  send('tar czf /tmp/backup.tgz -C /tmp tarsrc');
  send('tar tzf /tmp/backup.tgz');
  check('tar czf then tzf',
    out.slice(tarMark).includes('tarsrc/a.txt') &&
    out.slice(tarMark).includes('tarsrc/b.txt'));
  send('mkdir /tmp/tarout');
  send('tar xzf /tmp/backup.tgz -C /tmp/tarout');
  send('cat /tmp/tarout/tarsrc/a.txt');
  send('cat /tmp/tarout/tarsrc/b.txt');
  check('tar xzf round trip',
    out.slice(tarMark).includes('tar-alpha') &&
    out.slice(tarMark).includes('tar-beta'));
  send('man tar');
  check('man tar page',
    out.slice(tarMark).includes('tar -'));
  send('man tarcore');
  check('man tarcore page',
    out.slice(tarMark).includes('tar_read'));
  cleanupTmp('/tmp/backup.tgz /tmp/tarsrc/a.txt /tmp/tarsrc/b.txt ' +
    '/tmp/tarout/tarsrc/a.txt /tmp/tarout/tarsrc/b.txt');
  send('rmdir /tmp/tarsrc /tmp/tarout/tarsrc /tmp/tarout');
  const dcMark = out.length;
  send('echo 2 100 ^ p | dc');
  check('dc 2^100',
    out.slice(dcMark).includes(
      '1267650600228229401496703205376'));
  send('echo 10k 1 3 / p | dc');
  check('dc scale division',
    out.slice(dcMark).includes('.3333333333'));
  send('man dc');
  check('man dc page',
    out.slice(dcMark).includes('逆ポーランド式の多倍長電卓'));
  send('man bignum');
  check('man bignum page',
    out.slice(dcMark).includes('bn_add'));
  send('man decnum');
  check('man decnum page',
    out.slice(dcMark).includes('dec_add'));
  const bcMark = out.length;
  send('echo fact-test > /tmp/bc-prog.txt');
  send('echo define fact(n) { > /tmp/fact.bc');
  send('echo if (n == 0) return (1) >> /tmp/fact.bc');
  send('echo return (n * fact(n - 1)) >> /tmp/fact.bc');
  send('echo } >> /tmp/fact.bc');
  send('echo fact(50) >> /tmp/fact.bc');
  send('echo scale=20 >> /tmp/fact.bc');
  send('echo 4*a(1) >> /tmp/fact.bc');
  send('echo s(1) >> /tmp/fact.bc');
  send('cat /tmp/fact.bc | bc -l');
  check('bc fact(50)',
    out.slice(bcMark).includes(
      '30414093201713378043612608166064768844377641568960512000000000000'));
  check('bc pi via 4*a(1)',
    out.slice(bcMark).includes('3.14159265358979323844'));
  check('bc -l s(1)',
    out.slice(bcMark).includes('.84147098480789650665'));
  send('head -n 1 /usr/share/bc.library');
  check('bc.library installed',
    out.slice(bcMark).includes('bc.library -- bc -l math library'));
  send('man bc');
  check('man bc page',
    out.slice(bcMark).includes('多倍長電卓の言語'));
  const wcMark = out.length;
  send('echo あいうえお > /tmp/jp.txt');
  send('wc -m /tmp/jp.txt');
  send('wc -c /tmp/jp.txt');
  check('wc -m counts characters',
    /\s6 \/tmp\/jp\.txt/.test(out.slice(wcMark)));
  check('wc -c counts bytes',
    /\s16 \/tmp\/jp\.txt/.test(out.slice(wcMark)));
  send('man wc');
  check('man wc page',
    out.slice(wcMark).includes('文字数'));
  send('man setlocale');
  check('man setlocale page',
    out.slice(wcMark).includes('C.UTF-8'));
  const catHeadMark = out.length;
  send('cat -n /tmp/jp.txt');
  check('cat -n Japanese file',
    out.slice(catHeadMark).includes('あいうえお'));
  send('head -c 6 /tmp/jp.txt');
  check('head -c 6 Japanese file',
    out.slice(catHeadMark).includes('あい'));
  send('man cat');
  check('man cat page',
    out.slice(catHeadMark).includes('ファイルを連結して'));
  send('man head');
  check('man head page',
    out.slice(catHeadMark).includes('ファイルの先頭部分を'));
  const envMark = out.length;
  send('env');
  check('env shows initial environment',
    out.slice(envMark).includes('PATH=.:/bin:/usr/bin:/mnt/sd') &&
    out.slice(envMark).includes('HOME=/'));
  send('printenv HOME');
  send('export DEMO_MARK=demo-value');
  send('printenv DEMO_MARK');
  check('export then printenv',
    out.slice(envMark).includes('demo-value'));
  send('env DEMO_MARK=changed printenv DEMO_MARK');
  send('printenv DEMO_MARK');
  check('env prefix assignment only for child',
    out.slice(envMark).includes('changed') &&
    out.slice(envMark).split('changed').pop().includes('demo-value'));
  send('env -i ONLY=this env');
  check('env -i',
    out.slice(envMark).includes('ONLY=this') &&
    !out.slice(envMark).split('ONLY=this').pop().includes('PATH='));
  send('man env');
  check('man env page',
    out.slice(envMark).includes('env, printenv -'));
  send('man getenv');
  check('man getenv page',
    out.slice(envMark).includes('putenv は写しを取る'));
  send('man iwac');
  check('man iwac page',
    out.slice(envMark).includes('# iwac') &&
    out.slice(envMark).includes('N2176'));
  send('man readv');
  check('man readv page',
    out.slice(envMark).includes('# readv / writev'));
  // bc と日本語ファイルの分も片付けてから cp 確認へ進む
  // (枠の話は cleanupTmp のコメント参照)
  cleanupTmp('/tmp/jp.txt /tmp/bc-prog.txt /tmp/fact.bc');
  const cpMark = out.length;
  send('cp hello.txt /tmp/cp-copy.txt');
  send('cat /tmp/cp-copy.txt');
  check('cp hello.txt /tmp/cp-copy.txt',
    out.slice(cpMark).includes('Hello from the KosabaOS'));
  send('mv /tmp/cp-copy.txt /tmp/cp-moved.txt');
  send('ls /tmp');
  check('mv to /tmp/cp-moved.txt',
    out.slice(cpMark).includes('cp-moved.txt'));
  send('mkdir /tmp/cpdir');
  send('cp hello.txt /tmp/cpdir/a.txt');
  send('ls /tmp/cpdir');
  check('mkdir + cp into dir',
    out.slice(cpMark).includes('a.txt'));
  send('rm /tmp/cpdir/a.txt');
  send('rmdir /tmp/cpdir');
  send('rm /tmp/cp-moved.txt');
  send('ls /tmp');
  check('rm + rmdir cleanup',
    !out.slice(cpMark).split('ls /tmp').pop().includes('cp-moved.txt'));
  send('man cp');
  check('man cp page',
    out.slice(cpMark).includes('cp -'));
  const chmodMark = out.length;
  send('cp /usr/bin/true /tmp/chmod-prog');
  send('chmod -x /tmp/chmod-prog');
  send('/tmp/chmod-prog');
  check('chmod -x blocks execution',
    out.slice(chmodMark).includes('permission denied'));
  send('chmod +x /tmp/chmod-prog');
  send('/tmp/chmod-prog');
  send('echo chmod-run-ok');
  check('chmod +x allows execution',
    out.slice(chmodMark).includes('chmod-run-ok'));
  send('basename /usr/bin/chmod');
  send('dirname /usr/bin/chmod');
  check('basename and dirname',
    /(^|\n)chmod\r?\n/.test(out.slice(chmodMark)) &&
    out.slice(chmodMark).includes('/usr/bin'));
  send('cd /tmp');
  send('pwd');
  send('cd /');
  check('pwd prints working directory',
    out.slice(chmodMark).includes('/tmp'));
  send('man chmod');
  check('man chmod page',
    out.slice(chmodMark).includes('chmod -'));
  send('man basename');
  check('man basename page',
    out.slice(chmodMark).includes('basename -'));
  send('man dirname');
  check('man dirname page',
    out.slice(chmodMark).includes('dirname -'));
  send('man yes');
  check('man yes page',
    out.slice(chmodMark).includes('yes -'));
  send('man pwd');
  check('man pwd page',
    out.slice(chmodMark).includes('pwd -'));
  send('man queue');
  check('man queue page',
    out.slice(chmodMark).includes('queue -'));
  send('man abort');
  check('man abort page',
    out.slice(chmodMark).includes('abort -'));
  send('man endian');
  check('man endian page',
    out.slice(chmodMark).includes('endian -'));
  send('man fcntl');
  check('man fcntl page',
    out.slice(chmodMark).includes('fcntl -'));
  send('man open');
  check('man open page',
    out.slice(chmodMark).includes('open -'));
  send('man flock');
  check('man flock page',
    out.slice(chmodMark).includes('flock -'));
  cleanupTmp('/tmp/chmod-prog');
}

if (materials.includes('tako')) {
  send('ls /usr/share/licenses');
  check('ls /usr/share/licenses has tako.txt',
    out.includes('tako.txt'));
  send('man tako');
  check('man tako page',
    out.includes('tako - 6502 emulator'));
  const takoMark = out.length;
  sendRaw('tako /usr/share/tako/basic.bin\r');
  check('tako loaded', waitFor('tako: loaded', takoMark));
  check('tako BASIC memory prompt', waitFor('MEMORY SIZE?', takoMark));
  sendRaw('\r');
  // Wasm エミュレータ上では BASIC の入力受付まで時間がかかる
  // (実測で幅プロンプトまで約80秒) ため長めに待つ
  check('tako BASIC width prompt',
    waitFor('TERMINAL WIDTH?', takoMark, 240000));
  sendRaw('\r');
  check('tako BASIC banner',
    waitFor('OSI 6502 BASIC VERSION 1.0 REV 3.2', takoMark, 240000));
  sendRaw('PRINT 1+2\r');
  check('tako BASIC PRINT 1+2', waitFor(' 3 ', takoMark));
  sendRaw('10 INPUT "A=";A\r20 PRINT A*2\rRUN\r');
  check('tako BASIC INPUT prompt', waitFor('A=', takoMark));
  sendRaw('21\r');
  check('tako BASIC INPUT result', waitFor(' 42 ', takoMark));
  const before = prompts();
  sendRaw('\x1b');
  check('tako ESC returns to nish',
    runUntil(() => prompts() > before, 60000));
}

send('man wm');
check('man wm page',
  out.includes('wm - window manager'));

send('man paint');
check('man paint page',
  out.includes('paint - simple drawing'));
send('man sl');
check('man sl page',
  out.includes('sl - ls'));

send('man xmas');
check('man xmas page',
  out.includes('xmas - '));

// xmas の BGM: 仮想オーディオデバイスへ PCM が流れること。
// 5 コマ x 250ms x 8000Hz = 10000 サンプル x 2 バイト
// = 20000 バイトが
// FIFO (64KiB) に収まるので、吸い出しは実行後でよい
if (typeof riscv.audio_take_pcm === 'function') {
  riscv.audio_take_pcm(1 << 20); // 残りがあれば捨てる
  const xmasMark = out.length;
  check('xmas returns to prompt',
    send('COLUMNS=30 LINES=12 xmas -n 5'));
  check('xmas draws tree',
    out.slice(xmasMark).includes('Merry Christmas!'));
  // 終了時に端末リセット (ESC c) を出すこと。xterm.js の
  // 表示スクロール位置が戻らずプロンプト表示と入力位置が
  // 縦にずれる問題への手当て (2026-12-25)
  check('xmas resets terminal on exit',
    out.slice(xmasMark).includes('\x1bc\x1b[2J\x1b[H'));
  const pcm = riscv.audio_take_pcm(1 << 20);
  let nonzero = 0;
  for (const b of pcm) if (b !== 0) nonzero++;
  check('xmas BGM PCM bytes', pcm.length === 20000,
    pcm.length + ' bytes');
  check('xmas BGM PCM not silent', nonzero > pcm.length / 2,
    nonzero + '/' + pcm.length + ' nonzero');
  check('xmas BGM rate/channels',
    riscv.audio_rate() === 8000 &&
    riscv.audio_channels() === 1,
    riscv.audio_rate() + 'Hz ' + riscv.audio_channels() + 'ch');
  // 音声時計の書き戻し口 (画面と音の終わりを合わせる
  // ための再生済みフレーム数とストリーム世代)。
  // Node では再生する者が居ないので、xmas は進み停止を
  // 検出して諦め、close も待たずに返る形で上の確認が
  // 通っていること自体がその経路の確認になる
  check('audio clock write-back bindings',
    typeof riscv.audio_set_played === 'function' &&
    typeof riscv.audio_generation === 'function' &&
    riscv.audio_generation() >= 1,
    'generation=' + (typeof riscv.audio_generation === 'function'
      ? riscv.audio_generation() : 'n/a'));
  check('xmas -q returns to prompt',
    send('COLUMNS=30 LINES=12 xmas -q -n 2 -s 10'));
  check('xmas -q is silent',
    riscv.audio_take_pcm(1 << 20).length === 0);
}

// sl も終了時に端末リセット (ESC c) を出す (xmas と同じ
// スクロール位置ずれへの手当て)
{
  const slMark = out.length;
  check('sl returns to prompt',
    send('COLUMNS=30 LINES=12 sl -l'));
  check('sl resets terminal on exit',
    out.slice(slMark).includes('\x1bc\x1b[2J\x1b[H'));
}

send('man nosuchpage');
check('man error for missing page',
  out.includes('man: no manual entry for nosuchpage'));

fs.writeFileSync(path.join(__dirname, 'verify-log.txt'), out);
const failed = checks.filter(c => !c[1]).length;
console.log(failed === 0
  ? 'verify-demo: ALL PASS (' + checks.length + ' checks)'
  : 'verify-demo: ' + failed + ' FAIL');
process.exit(failed === 0 ? 0 : 1);
