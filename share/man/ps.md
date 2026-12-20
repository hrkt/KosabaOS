# ps - プロセスと PID の一覧

## Synopsis

    ps

## Description

Nish の組み込み `ps` は、カーネルタスクの一覧に
続けて、実行単位 (前面の exec の各段とジョブ) の
一覧を出す。

    pid N: <名前> <状態> cpu=<ミリ秒> ppid=M
    pid N: <名前> <状態> cpu=<ミリ秒> ppid=M job=K

PID は実行単位ごとに順に割り当てられ、上限
(既定は BSD 系と同じ 99999、ビルド時の環境変数
KOSABA_PID_MAX で変更可) に達したら 1 へ戻って
空いている番号を探す。使用中の番号は飛ばすので、
終わった番号が再利用されるのは一周後になる。
最初に起動する
getty が PID 1 で、常駐 (clock / vtcon / oledcon) と
Nish と前面コマンドと背景ジョブは、起動した順に
番号が増える。ppid は親 PID (exec の親、または
ジョブの起動元) で、getty の ppid は 0。job=K は
ジョブ番号で、ジョブの行にだけ付く。

前面は exec の全段が根から最深まで並び、最深以外は
親として凍結中なので waiting と出る。状態は
running / waiting / sleeping / pipe / input /
stopped / done のいずれか。cpu は起動以来の積算
ミリ秒で、待ち時間は数えない。

PID へのシグナル送信は `nikill <pid>` か、外部版の
kill コマンドで行う。仕様の正本は
doc/syscalls.md の PID の節。

## See Also

`man signal`、`man nish` の nikill と jobs。
