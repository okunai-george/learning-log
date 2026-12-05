#!/bin/bash
# new_code - выпустить пользователю новый TOTP-секрет и показать QR-код
# для Google Authenticator. Старый секрет заменяется, старые коды перестают работать.
#
# Использование: sudo new_code <имя_пользователя>
set -euo pipefail

DIR=/etc/pam_mytotp          # здесь PAM-модуль ищет секреты
ISSUER="ITMO-Lab8"           # название, которое увидишь в приложении (без пробелов)

if [ "$EUID" -ne 0 ]; then
    echo "Нужен root: sudo new_code <имя_пользователя>" >&2
    exit 1
fi

user="${1:-}"
if ! [[ "$user" =~ ^[a-z_][a-z0-9_-]{0,31}$ ]]; then
    echo "Использование: sudo new_code <имя_пользователя>" >&2
    exit 1
fi
if ! id "$user" >/dev/null 2>&1; then
    echo "Нет такого пользователя: $user" >&2
    exit 1
fi
if ! command -v qrencode >/dev/null 2>&1; then
    echo "Не найден qrencode (Debian: apt install qrencode, Rocky: dnf install qrencode из EPEL)" >&2
    exit 1
fi

# Каталог секретов: только root
install -d -m 700 -o root -g root "$DIR"

# 20 случайных байт (160 бит) -> base32 -> 32 символа без '='
secret=$(head -c 20 /dev/urandom | base32 | tr -d '=\n')

# Пишем во временный файл и подменяем атомарно, чтобы не остаться без секрета при сбое
umask 077
tmp=$(mktemp "$DIR/.tmp.XXXXXX")
printf '%s\n' "$secret" > "$tmp"
mv -f "$tmp" "$DIR/$user"

uri="otpauth://totp/${ISSUER}:${user}?secret=${secret}&issuer=${ISSUER}&algorithm=SHA1&digits=6&period=30"

echo "Новый секрет для пользователя '$user' выпущен, старый больше не действует."
echo
qrencode -t ANSIUTF8 "$uri"
echo
echo "Если QR не отображается, введи вручную (ключ времени): $secret"
echo "URI: $uri"
