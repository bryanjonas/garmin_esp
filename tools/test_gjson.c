#include "../main/garmin_json.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static int fails;
static void rt(const char *json)
{
    cJSON *a = cJSON_Parse(json);
    size_t n; uint8_t *e = garmin_json_encode(a, &n);
    cJSON *b = e ? garmin_json_decode(e, n) : NULL;
    char *sa = cJSON_PrintUnformatted(a), *sb = b ? cJSON_PrintUnformatted(b) : NULL;
    if (!sb || strcmp(sa, sb)) { printf("FAIL %s -> %s\n", sa, sb ? sb : "(null)"); fails++; }
    else printf("ok   %s (%zu bytes)\n", sa, n);
    free(sa); free(sb); free(e); cJSON_Delete(a); cJSON_Delete(b);
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "hex")) {   /* encode argv[2] and print hex, for cross-check against the Java layout */
        cJSON *a = cJSON_Parse(argv[2]); size_t n; uint8_t *e = garmin_json_encode(a, &n);
        for (size_t i = 0; i < n; i++) printf("%02x", e[i]); printf("\n"); return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "dec")) {   /* hex on argv[2] -> JSON */
        size_t n = strlen(argv[2]) / 2; uint8_t *b = malloc(n);
        for (size_t i = 0; i < n; i++) { unsigned v; sscanf(argv[2] + 2 * i, "%2x", &v); b[i] = v; }
        cJSON *j = garmin_json_decode(b, n); char *t = j ? cJSON_PrintUnformatted(j) : NULL; puts(t ? t : "DECODE_FAILED"); return t ? 0 : 1;
    }
    rt("{}"); rt("[]"); rt("\"hello\""); rt("42"); rt("-7"); rt("true"); rt("null"); rt("3.5"); rt("0.1");
    rt("{\"a\":1,\"b\":\"x\",\"c\":[1,2,{\"d\":null,\"e\":false}],\"f\":{\"g\":{\"h\":\"x\"}}}");
    rt("{\"Authorization\":\"Bearer abc.def\",\"Content-Type\":\"application/json\"}");
    rt("[\"a\",\"a\",\"b\",[\"a\",[]],{}]");
    rt("{\"big\":4294967296,\"neg\":-2147483648,\"f\":1.5,\"d\":0.123456789012}");
    rt("{\"state\":\"on\",\"attributes\":{\"friendly_name\":\"Lamp\",\"brightness\":128},\"entities\":[{\"id\":\"light.a\",\"s\":\"on\"},{\"id\":\"light.b\",\"s\":\"off\"}]}");
    if (fails) { printf("%d FAILED\n", fails); return 1; }
    puts("ALL OK"); return 0;
}
