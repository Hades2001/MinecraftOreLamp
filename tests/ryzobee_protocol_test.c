#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ryzobee_protocol.h"

static void parse_ok(const char *text)
{
    cJSON *json = ryzobee_parse(text, strlen(text));
    assert(json);
    cJSON_Delete(json);
}

int main(void)
{
    assert(ryzobee_uuid("12345678-1234-4234-8234-123456789012"));
    assert(!ryzobee_uuid("12345678-1234-4234-8234-12345678901x"));
    assert(!ryzobee_uuid(""));
    assert(ryzobee_token("ESP32-S3", 80));
    assert(!ryzobee_token("../v2", 80));
    assert(!ryzobee_token("未标注", 80));
    assert(ryzobee_hex256("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
    assert(!ryzobee_hex256("0123456789abcdef"));
    time_t a, b;
    assert(ryzobee_timestamp("2026-11-03T04:00:00Z", &a));
    assert(a == 1793678400);
    assert(ryzobee_timestamp("2026-11-03T12:00:00.123456+08:00", &b) && a == b);
    assert(ryzobee_timestamp("2026-11-03T00:00:00-04:00", &b) && a == b);
    assert(ryzobee_timestamp("2028-02-29T00:00:00Z", &b));
    const char *bad_times[] = {"2026-02-29T00:00:00Z", "2026-04-31T00:00:00Z", "2026-11-03T24:00:00Z",
        "2026-11-03T00:60:00Z", "2026-11-03T00:00:00", "2026-11-03T00:00:00Zjunk",
        "2026-11-03T00:00:00+14:01", "2026-11-03T00:00:00+00:99", "2026-11-03T00:00:00.Z"};
    for (unsigned i = 0; i < sizeof(bad_times)/sizeof(bad_times[0]); ++i) assert(!ryzobee_timestamp(bad_times[i], &b));
    assert(ryzobee_download_url("https://oss.ryzobee.com/device/firmware/a.bin?q-signature=abc%2Fdef"));
    const char *urls[] = {"http://oss.ryzobee.com/device/a", "https://oss.ryzobee.com.evil/device/a",
        "https://oss.ryzobee.com@evil/device/a", "https://oss.ryzobee.com/device/../a",
        "https://oss.ryzobee.com/device/%2e%2e/a", "https://oss.ryzobee.com/device/a#x",
        "https://oss.ryzobee.com/device/", "https://oss.ryzobee.com/device/a\r\nX:1"};
    for (unsigned i = 0; i < sizeof(urls)/sizeof(urls[0]); ++i) assert(!ryzobee_download_url(urls[i]));
    parse_ok("{\"data\":{\"x\":1},\"text\":\"{[text]}\"}\n");
    const char *bad_json[] = {"{}junk", "[]", "null", "{\"a\":1,\"a\":2}",
        "{\"a\":{\"b\":1,\"b\":2}}", "{\"a\":\"test\\u0000suffix\"}", "{\"a\":1"};
    for (unsigned i = 0; i < sizeof(bad_json)/sizeof(bad_json[0]); ++i)
        assert(!ryzobee_parse(bad_json[i], strlen(bad_json[i])));
    assert(!ryzobee_parse("{}\0junk", 7));
    char deep[4096];
    memset(deep, '[', sizeof(deep));
    deep[0] = '{';
    assert(!ryzobee_parse(deep, sizeof(deep)));
    puts("PASS: UUID, metadata, UTC/offset/calendar expiry, download allowlist, strict JSON and depth limit");
    return 0;
}
