#!/bin/bash
# Тест модуля zeroblk. Запуск: sudo ./test.sh
# (перед этим собрать модуль командой make)

DEV=/dev/zeroblk
SIZE_MB=64
PASS=0
FAIL=0

ok()   { echo "  [OK]   $1"; PASS=$((PASS+1)); }
bad()  { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); }

if [ "$(id -u)" -ne 0 ]; then
	echo "Запустите через sudo: sudo ./test.sh"
	exit 1
fi

if [ ! -f zeroblk.ko ]; then
	echo "Нет zeroblk.ko - сначала выполните make"
	exit 1
fi

# Если модуль остался от прошлого запуска - выгружаем
lsmod | grep -q '^zeroblk' && rmmod zeroblk

echo "== 1. Загрузка модуля (size_mb=$SIZE_MB)"
if insmod zeroblk.ko size_mb=$SIZE_MB; then ok "insmod"; else bad "insmod"; exit 1; fi
udevadm settle 2>/dev/null
sleep 1

echo "== 2. Устройство в системе"
if [ -b "$DEV" ]; then ok "$DEV - блочное устройство"; else bad "$DEV не найден"; fi
ls -l "$DEV"
lsblk "$DEV"

echo "== 3. Размер и режим только для чтения"
SIZE=$(blockdev --getsize64 "$DEV")
[ "$SIZE" -eq $((SIZE_MB*1024*1024)) ] && ok "размер $SIZE байт" || bad "размер $SIZE"
[ "$(blockdev --getro "$DEV")" = "1" ] && ok "read-only = 1" || bad "диск не read-only"

echo "== 4. Чтение через кэш страниц: всё устройство совпадает с /dev/zero"
if cmp -n "$SIZE" "$DEV" /dev/zero; then ok "все $SIZE байт - нули"; else bad "найдены ненулевые байты"; fi

echo "== 5. Чтение после сброса кэша (запросы снова идут в драйвер) со смещением"
# Сбрасываем кэш страниц устройства, чтобы чтение не взялось из памяти,
# а дошло до zeroblk_queue_rq. (dd iflag=direct не используем: в Ubuntu 25.10+
# dd - это uutils, и с O_DIRECT он падает с "Invalid input".)
blockdev --flushbufs "$DEV"
if dd if="$DEV" bs=4096 skip=1000 count=256 status=none | cmp -n $((4096*256)) - /dev/zero; then
	ok "чтение 1 МиБ со смещением 4000 КиБ - нули"
else
	bad "чтение со смещением"
fi
echo "   Пример содержимого (hexdump):"
dd if="$DEV" bs=512 count=1 status=none | hexdump -C

echo "== 6. Чтение за концом устройства возвращает 0 байт (EOF)"
N=$(dd if="$DEV" bs=1M skip=$SIZE_MB count=1 status=none | wc -c)
[ "$N" -eq 0 ] && ok "за концом прочитано 0 байт" || bad "за концом прочитано $N байт"

echo "== 7. Запись должна быть отклонена"
if dd if=/dev/urandom of="$DEV" bs=4096 count=1 oflag=direct status=none 2>/tmp/zb_err; then
	bad "запись прошла, а не должна"
else
	ok "запись отклонена: $(head -n1 /tmp/zb_err)"
fi

echo "== 8. Скорость чтения (весь диск, после сброса кэша)"
blockdev --flushbufs "$DEV"
dd if="$DEV" of=/dev/null bs=1M 2>&1 | tail -n1

echo "== 9. Выгрузка модуля"
if rmmod zeroblk; then ok "rmmod"; else bad "rmmod"; fi
[ ! -e "$DEV" ] && ok "$DEV удалён" || bad "$DEV остался"

echo "== Сообщения ядра:"
dmesg | grep zeroblk | tail -n 5

echo
echo "Итог: пройдено $PASS, провалено $FAIL"
[ "$FAIL" -eq 0 ]
