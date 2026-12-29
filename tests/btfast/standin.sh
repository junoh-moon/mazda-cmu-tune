#!/bin/sh
# car/btfast-set.c protocol. The touch fixture checks the command and exit codes;
# btfast_stock_test.sh exercises the real client and Mazda settings server.
F=${CMUTUNE_ROOT:?fixture root required}
case "$#:$1" in 1:get|1:on|1:off) ;; *) exit 2;; esac
echo "$1" >> "$F/setting.calls"
# work() in car/btfast-set.c reads the current value before every command.
if [ -f "$F/refuse_next_read" ]; then
    rm -f "$F/refuse_next_read"; echo "missed $1" >> "$F/setting.calls"; exit 1
fi
[ -f "$F/setting" ] || exit 1
# "on" also fails when the value is already ours: the client flushes and reads back again.
[ "$1:$(cat "$F/setting")" != on:2000 ] || [ ! -f "$F/setting.failon" ] || exit 1
case "$1:$(cat "$F/setting")" in
    on:5000|off:2000)
        [ ! -f "$F/setting.fail$1" ] || exit 1
        if [ "$1" = on ]; then echo 2000; else echo 5000; fi > "$F/setting" || exit 1
        # Interrupted after set but before flush (btfast_stock_test.sh).
        [ "$1" != on ] || [ ! -f "$F/setting.cuton" ] || exit 1
        [ "$1" != off ] || [ ! -f "$F/setting.cut" ] || exit 1;;
esac
v=$(cat "$F/setting")
case "$v" in 5000) echo btfast=stock;; 2000) echo btfast=ours;; *) echo "btfast=other:$v"; exit 3;; esac
