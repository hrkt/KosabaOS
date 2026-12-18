# signal - Ctrl-C and signals

## Synopsis

    sig_disposition syscall (28): a0 = シグナル番号、
        a1 = 0 既定 / 1 無視 / 2 捕捉 / -1 問い合わせ /
        3 保留の確認と消去
    console_mode syscall (29): a0 = 0 cooked / 1 raw /
        負 問い合わせ
    kill syscall (84): a0 = PID、
        a1 = シグナル番号 (0 = 存在確認)
    getpid syscall (83): a0 = 0 自分 / 1 親
    job_kill syscall (23): a0 = ジョブ番号、
        a1 = シグナル番号 (0 = SIGKILL、互換用)

## Description

シグナルは SIGINT (2)、SIGKILL (9)、SIGTERM (15) の
3つだけを持つ。番号は Linux / BSD と共通の値である。

Ctrl-C はカーネル入力層で検出する。cooked モード
(既定) では 0x03 は文字として配られず、コンソールの
前面の実行単位への SIGINT になる。常駐ジョブと
バックグラウンドジョブは対象にならない。raw モード
では 0x03 も文字として配られるので、エディタや
paint のようなプログラムは console_mode で raw に
して制御文字を自分で扱える。設定したプログラムが
終わると cooked へ戻る。

動作は実行単位ごと (exec の段・ジョブごと) に
既定 / 無視 / 捕捉を持つ。既定は終了、無視は捨てる、
捕捉は保留フラグを立ててコンソール入力と sleep_ms の
待ちを -4 (EINTR 相当) で打ち切る。非同期ハンドラは
無い。捕捉したプログラムは待ちの -4 か保留確認
(sig_disposition の a1 = 3) で気づき、後始末して
終わるか続行するかを決める。SIGKILL は無視も捕捉も
できない。

送信は kill (84) で、対象の指定は PID である。
PID は実行単位ごとに順に割り当てられ、上限
(既定は BSD 系と同じ 99999、ビルド時の環境変数
KOSABA_PID_MAX で変更可) に達したら 1 へ戻って
空いている番号を探す (使用中は飛ばす)。
getty が PID 1 で、常駐と Nish と
前面コマンドと背景ジョブは起動した順に増える。
自分の PID と親 PID は getpid (83) で得られる。
対象にできるのはジョブと前面の最深の段で、前面の
祖先 (exec で凍結中の親) は子が走っている間は
対象にできない。自分自身への送信もできる。
ジョブ番号で送る job_kill (23) は互換として残る。
Nish の組み込み nikill は素の数字を PID 指定、
%N をジョブ番号指定として受ける。素の kill は
外部版コマンドの名前として空けてある。

シグナルで終わった場合の終了ステータスは
`-(100 + シグナル番号)` (SIGINT = -102、
SIGKILL = -109、SIGTERM = -115) で、exec と
job_wait の戻り値と、ジョブ一覧の done status に
現れる。

exec の子と job_run のジョブは、親・起動元の無視
設定を引き継ぎ、捕捉設定は既定へ戻る。Nish は
プロンプト入力中の Ctrl-C を捕捉し、行キャンセル
として扱う。

オーディオを開いたプログラムが閉じずに終わった場合
(シグナル終了を含む) は、カーネルがオーディオを
止める。リングの残りは捨てられ、要約行に
interrupted と残る。

パイプライン全体への一斉送信 (プロセスグループ
相当) はまだ無い。Ctrl-C はコンソールの持ち主の段へ
行き、もう一方の段はパイプの EOF や読み手不在で
終わるか、次の Ctrl-C の対象になる。

仕様の正本は doc/syscalls.md のシグナルの節、設計は
doc/signal-design.md。

## See Also

Nish の nikill (`man nish`)、ps (`man ps`)、パイプ (`man pipe`)。
