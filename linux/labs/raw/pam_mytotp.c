/*
 * pam_mytotp.so - второй фактор (TOTP, RFC 6238) для PAM.
 *
 * Секрет пользователя лежит в /etc/pam_mytotp/<user> (владелец root, права 0600),
 * в формате base32. Выпускает и меняет его команда new_code.
 *
 * Сборка:
 *   gcc -Wall -Wextra -O2 -fPIC -shared -o pam_mytotp.so pam_mytotp.c -lpam -lcrypto
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <endian.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#define PAM_SM_AUTH
#include <security/pam_modules.h>
#include <security/pam_ext.h>

#define SECRET_DIR "/etc/pam_mytotp"
#define TOTP_STEP  30            /* секунд на один код */

/* Декодер base32 (RFC 4648). Возвращает число байт ключа. */
static int base32_decode(const char *encoded, unsigned char *out, int out_size)
{
    uint32_t buffer = 0;
    int bits = 0, count = 0;

    for (const char *p = encoded; *p; ++p) {
        int ch = toupper((unsigned char)*p), val;
        if (ch >= 'A' && ch <= 'Z')      val = ch - 'A';
        else if (ch >= '2' && ch <= '7') val = ch - '2' + 26;
        else continue;                   /* '=' и пробелы пропускаем */

        buffer = (buffer << 5) | (uint32_t)val;
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            if (count < out_size)
                out[count++] = (buffer >> bits) & 0xFF;
            buffer &= (1u << bits) - 1;  /* не даём буферу переполниться */
        }
    }
    return count;
}

/* 6-значный код TOTP для заданного номера 30-секундного окна (RFC 4226/6238). */
static int totp_for_counter(const unsigned char *key, int key_len, uint64_t counter)
{
    uint64_t msg = htobe64(counter);
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hash_len = 0;

    if (!HMAC(EVP_sha1(), key, key_len, (const unsigned char *)&msg,
              sizeof(msg), hash, &hash_len))
        return -1;

    int o = hash[hash_len - 1] & 0x0F;   /* динамическое усечение */
    uint32_t bin = ((uint32_t)(hash[o] & 0x7F) << 24) |
                   ((uint32_t)hash[o + 1] << 16) |
                   ((uint32_t)hash[o + 2] << 8)  |
                    (uint32_t)hash[o + 3];
    return (int)(bin % 1000000);
}

/* Читает секрет пользователя из файла. 0 - успех, -1 - отказ. */
static int load_secret(pam_handle_t *pamh, const char *user, char *out, size_t out_size)
{
    char path[256];
    size_t n = strlen(user);

    /* Имя приходит от того, кто логинится: не даём вставить '/' или '..' в путь. */
    if (n == 0 || n > 64 || user[0] == '.') {
        pam_syslog(pamh, LOG_ERR, "rejected suspicious user name");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)user[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) {
            pam_syslog(pamh, LOG_ERR, "rejected suspicious user name");
            return -1;
        }
    }

    snprintf(path, sizeof(path), SECRET_DIR "/%s", user);

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        pam_syslog(pamh, LOG_ERR, "no TOTP secret for user %s", user);
        return -1;
    }

    /* Секрет должен быть обычным файлом root с правами 0600. */
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != 0 || (st.st_mode & 077) != 0) {
        pam_syslog(pamh, LOG_ERR, "unsafe owner or permissions on %s", path);
        close(fd);
        return -1;
    }

    ssize_t r = read(fd, out, out_size - 1);
    close(fd);
    if (r <= 0)
        return -1;
    out[r] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    return 0;
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags,
                                   int argc, const char **argv)
{
    (void)flags; (void)argc; (void)argv;

    const char *user = NULL;
    if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user)
        return PAM_AUTH_ERR;

    char secret[128];
    if (load_secret(pamh, user, secret, sizeof(secret)) != 0)
        return PAM_AUTH_ERR;                       /* нет секрета - отказ */

    unsigned char key[64];
    int key_len = base32_decode(secret, key, sizeof(key));
    explicit_bzero(secret, sizeof(secret));
    if (key_len <= 0)
        return PAM_AUTH_ERR;

    char *input = NULL;
    int rc = pam_prompt(pamh, PAM_PROMPT_ECHO_OFF, &input, "Enter 2FA TOTP code: ");
    if (rc != PAM_SUCCESS || !input) {
        explicit_bzero(key, sizeof(key));
        return PAM_AUTH_ERR;
    }

    /* Принимаем строго 6 цифр. */
    int user_code = -1;
    if (strlen(input) == 6) {
        int all_digits = 1;
        for (int i = 0; i < 6; i++)
            if (!isdigit((unsigned char)input[i])) all_digits = 0;
        if (all_digits)
            user_code = atoi(input);
    }
    explicit_bzero(input, strlen(input));
    free(input);

    /* Текущее окно и соседние (+-30 с): запас на рассинхрон часов. */
    int ok = 0;
    uint64_t now = (uint64_t)(time(NULL) / TOTP_STEP);
    if (user_code >= 0) {
        for (int i = -1; i <= 1; ++i) {
            int c = totp_for_counter(key, key_len, now + (uint64_t)(int64_t)i);
            if (c >= 0 && c == user_code)
                ok = 1;
        }
    }
    explicit_bzero(key, sizeof(key));

    if (!ok) {
        pam_syslog(pamh, LOG_NOTICE, "invalid TOTP code for user %s", user);
        return PAM_AUTH_ERR;
    }
    return PAM_SUCCESS;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags,
                              int argc, const char **argv)
{
    (void)pamh; (void)flags; (void)argc; (void)argv;
    return PAM_SUCCESS;
}
