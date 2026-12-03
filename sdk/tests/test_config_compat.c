#include "pilot_sdk.h"
#include <assert.h>
#include <stdio.h>
static const char *contents;
static int reads, writes, omit_nul;
static char saved[128];
struct sample { int mode, lcd, keep; };
static const PilotConfigInt fields[] = {
    PILOT_CONFIG_INT(struct sample, mode, 2, 0, 5),
    PILOT_CONFIG_INT(struct sample, lcd, 1, 0, 1),
};
static const PilotConfigSchema schema = PILOT_CONFIG_SCHEMA(struct sample, fields, 128);
static PilotStatus read_config(const PilotFileApi *f, const char *n, char *b, size_t cap) {
    (void)f; (void)n; ++reads; if (!contents) return PILOT_STATUS_NOT_FOUND;
    size_t len = strlen(contents); if (len >= cap) return PILOT_STATUS_RANGE;
    memcpy(b, contents, len + !omit_nul); return PILOT_STATUS_OK;
}
static PilotStatus write_config(const PilotFileApi *f, const char *n, const char *b) {
    (void)f; (void)n; (void)b; return PILOT_STATUS_IO;
}
static PilotStatus save_config(const PilotFileApi *f, const char *n, const char *b) {
    (void)f; assert(!strcmp(n, "config.txt")); ++writes;
    snprintf(saved, sizeof(saved), "%s", b);
    return PILOT_STATUS_OK;
}
static void test_service(const PilotApi *api, PilotFileApi *file) {
    PilotSdk storage;
    const PilotSdk *sdk = pilot_sdk_bind(&storage, api);
    struct sample config = {0, 0, 42};
    char input[129];
    memset(input, ' ', sizeof(input));
    memcpy(input, "mode=3\t\r\nlcd=0\t", strlen("mode=3\t\r\nlcd=0\t"));
    for (size_t len = 126; len <= 128; ++len) {
        input[len] = 0;
        contents = input;
        reads = 0;
        assert(sdk->config->load(sdk->config, "config.txt", &config, &schema)
               == (len == 128 ? PILOT_STATUS_RANGE : PILOT_STATUS_OK));
        assert(reads == 1 && config.keep == 42);
        assert(config.mode == (len == 128 ? 2 : 3));
        assert(config.lcd == (len == 128 ? 1 : 0));
        input[len] = ' ';
    }
    contents = "mode=3";
    omit_nul = 1;
    assert(sdk->config->load(sdk->config, "config.txt", &config, &schema) == PILOT_STATUS_RANGE);
    omit_nul = 0;
    contents = NULL;
    assert(sdk->config->load(sdk->config, "config.txt", &config, &schema) == PILOT_STATUS_NOT_FOUND);
    assert(config.mode == 2 && config.lcd == 1);
    contents = "mode=4  \t\r\n";
    assert(sdk->config->load(sdk->config, "config.txt", &config, &schema) == PILOT_STATUS_OK);
    assert(config.mode == 4 && config.lcd == 1);
    assert(sdk->config->save(sdk->config, "config.txt", &config, &schema) == PILOT_STATUS_IO);
    file->write = save_config;
    assert(sdk->config->save(sdk->config, "config.txt", &config, &schema) == PILOT_STATUS_OK);
    assert(writes == 1 && !strcmp(saved, "mode=4\nlcd=1\n"));
    config.mode = 99;
    assert(sdk->config->save(sdk->config, "config.txt", &config, &schema) == PILOT_STATUS_RANGE);
    PilotConfigSchema tiny = schema;
    tiny.text_capacity = 8; config.mode = 4;
    assert(sdk->config->save(sdk->config, "config.txt", &config, &tiny) == PILOT_STATUS_RANGE);
    assert(writes == 1);
}
int main(void) {
    PilotFileApi file = {0}; PilotApi api = {0}; char buf[128];
    api.abi_version = PILOT_ABI_VERSION; api.struct_size = sizeof(api); api.file = &file;
    file.struct_size = sizeof(file); file.read = read_config; file.write = write_config;
    assert(pm_config_read(&api, "config.txt", buf, sizeof(buf)) == PILOT_STATUS_NOT_FOUND);
    contents = "othermode=5\r\nmode=3\r\nsrc=1\nlcd=0\nevf=1\nhdmi=0\n";
    assert(pm_config_read(&api, "config.txt", buf, sizeof(buf)) == PILOT_STATUS_OK);
    assert(pm_config_int(buf,"mode",0,0,5) == 3);
    assert(pm_config_int(buf,"src",0,0,1) == 1);
    assert(pm_config_int(buf,"lcd",1,0,1) == 0);
    assert(pm_config_int("othermode=5\n", "mode", 0, 0, 5) == 0);
    assert(pm_config_int("mode=3x\n", "mode", 0, 0, 5) == 0);
    assert(pm_config_int("mode=999999999999999999999\n", "mode", 2, 0, 5) == 2);
    assert(pm_config_int("lcd=2\n", "lcd", 1, 0, 1) == 1);
    assert(pm_config_int("mode=\n4\n", "mode", 0, 0, 5) == 0);
    assert(pm_config_write(&api, "config.txt", "mode=1\n", 8) == PILOT_STATUS_IO);
    test_service(&api, &file);
    file.struct_size = offsetof(PilotFileApi, write);
    assert(pm_config_write(&api, "config.txt", "mode=1\n", 8) == PILOT_STATUS_UNSUPPORTED);
    file.struct_size = offsetof(PilotFileApi, read);
    assert(pm_config_read(&api, "config.txt", buf, sizeof(buf)) == PILOT_STATUS_UNSUPPORTED);
    api.struct_size = offsetof(PilotApi, file);
    assert(pm_config_read(&api, "config.txt", buf, sizeof(buf)) == PILOT_STATUS_UNSUPPORTED);
    assert(!pm_api_compatible(&api, sizeof(api)));
    api.struct_size = sizeof(api); api.abi_version = 1;
    assert(!pm_api_compatible(&api, sizeof(api)));
    puts("config and compatibility tests passed"); return 0;
}
