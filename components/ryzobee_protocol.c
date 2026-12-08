#include "ryzobee_protocol.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

const char *ryzobee_string(const cJSON *object, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

bool ryzobee_uuid(const char *s)
{
    if (!s || strlen(s) != 36) return false;
    for (int i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

bool ryzobee_hex256(const char *s)
{
    if (!s || strlen(s) != 64) return false;
    for (int i = 0; i < 64; ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return true;
}

bool ryzobee_token(const char *s, size_t max_length)
{
    if (!s || !*s || strlen(s) > max_length || !isalnum((unsigned char)*s)) return false;
    for (; *s; ++s)
        if ((unsigned char)*s > 127 || (!isalnum((unsigned char)*s) && !strchr("._-", *s))) return false;
    return true;
}

bool ryzobee_timestamp(const char *s, time_t *result)
{
    /* UTC or explicit offset; accept the fractional seconds emitted by Django. */
    if (!s || strlen(s) < 20) return false;
    const int separators[] = {4, 7, 10, 13, 16};
    const char expected[] = "--T::";
    for (int i = 0; i < 19; ++i) {
        bool separator = false;
        for (int j = 0; j < 5; ++j) if (i == separators[j]) {
            if (s[i] != expected[j]) return false;
            separator = true;
        }
        if (!separator && !isdigit((unsigned char)s[i])) return false;
    }
    int y, m, d, hh, mm, ss;
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &m, &d, &hh, &mm, &ss) != 6) return false;
    static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (y < 2020 || y > 2099 || m < 1 || m > 12 || d < 1 ||
        d > days[m-1] + (m == 2 && y % 4 == 0) || hh > 23 || mm > 59 || ss > 59) return false;
    const char *p = s + 19;
    if (*p == '.') {
        ++p;
        if (!isdigit((unsigned char)*p)) return false;
        while (isdigit((unsigned char)*p)) ++p;
    }
    int offset = 0;
    if (*p == 'Z' && !p[1]) { /* UTC */ }
    else if ((*p == '+' || *p == '-') && strlen(p) == 6 && p[3] == ':' &&
             isdigit((unsigned char)p[1]) && isdigit((unsigned char)p[2]) &&
             isdigit((unsigned char)p[4]) && isdigit((unsigned char)p[5])) {
        int hours = (p[1]-'0')*10+p[2]-'0', minutes = (p[4]-'0')*10+p[5]-'0';
        if (hours > 14 || minutes > 59 || (hours == 14 && minutes)) return false;
        offset = (hours * 60 + minutes) * 60 * (*p == '+' ? 1 : -1);
    } else return false;
    /* Independent of process TZ and libc timegm availability. */
    int64_t n = 0;
    for (int year = 1970; year < y; ++year)
        n += 365 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    for (int month = 1; month < m; ++month) n += days[month-1] + (month == 2 && y % 4 == 0);
    *result = (time_t)((n+d-1)*86400 + hh*3600 + mm*60 + ss - offset);
    return true;
}

bool ryzobee_download_url(const char *url)
{
    const char prefix[] = "https://oss.ryzobee.com/device/";
    if (!url || strncmp(url, prefix, sizeof(prefix)-1) || strlen(url) > 4096) return false;
    const char *path = url + sizeof(prefix)-1;
    if (!*path || *path == '?' || *path == '/') return false;
    for (const char *p = url; *p; ++p)
        if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127 || *p == '\\' || *p == '#') return false;
    /* Do not let HTTP normalization escape the approved path. */
    size_t path_len = strcspn(path, "?");
    for (size_t i = 0; i < path_len; ++i)
        if (path[i] == '%' || (path[i] == '.' && (i == 0 || path[i-1] == '/') &&
            (i+1 == path_len || path[i+1] == '/' || path[i+1] == '.'))) return false;
    return true;
}

static bool unique_tree(const cJSON *node, unsigned depth)
{
    if (depth > 12) return false;
    unsigned count = 0;
    for (const cJSON *v = node->child; v; v = v->next) {
        if (++count > 128) return false;
        if (cJSON_IsObject(node)) {
            if (!v->string) return false;
            for (const cJSON *other = v->next; other; other = other->next)
                if (other->string && !strcmp(v->string, other->string)) return false;
        }
        if (!unique_tree(v, depth+1)) return false;
    }
    return true;
}

cJSON *ryzobee_parse(const char *text, size_t length)
{
    if (!text || !length || length > RYZOBEE_MAX_MESSAGE || memchr(text, 0, length)) return NULL;
    /* Reject deep input before cJSON's recursive parser can use the task stack. */
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (size_t i = 0; i < length; ++i) {
        char c = text[i];
        if (quoted) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') { if (++depth > 12) return NULL; }
        else if (c == '}' || c == ']') { if (!depth) return NULL; --depth; }
    }
    if (depth || quoted) return NULL;
    /* cJSON strings cannot represent an embedded decoded NUL. Reject that escape. */
    for (size_t i = 0; i + 5 < length; ++i)
        if (text[i] == '\\' && !memcmp(text+i, "\\u0000", 6)) return NULL;
    const char *end = NULL;
    cJSON *json = cJSON_ParseWithLengthOpts(text, length, &end, false);
    if (json && end) while (end < text + length && strchr(" \t\r\n", *end)) ++end;
    if (!cJSON_IsObject(json) || end != text+length || !unique_tree(json, 0)) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}
