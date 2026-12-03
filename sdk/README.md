# Pilot SDK configuration

Include `pilot_sdk.h` in a module. Bind once in `pilot_module_init`, before publishing callbacks or starting workers. This is a header-only module helper, not a change to `PilotApi`.

```c
#include "pilot_sdk.h"

struct Settings { int mode; int lcd; };
static PilotSdk sdk_storage;
static const PilotSdk *sdk;
static const PilotConfigInt fields[] = {
    PILOT_CONFIG_INT(struct Settings, mode, 0, 0, 5),
    PILOT_CONFIG_INT(struct Settings, lcd, 1, 0, 1),
};
static const PilotConfigSchema schema =
    PILOT_CONFIG_SCHEMA(struct Settings, fields, 128);

/* In pilot_module_init: sdk = pilot_sdk_bind(&sdk_storage, api); */
static PilotStatus load_settings(struct Settings *settings) {
    return sdk->config->load(sdk->config, "config.txt", settings, &schema);
}
```

Each field must be an `int`. The service reads once, fills defaults for
missing/invalid values, and returns the file status separately. It accepts
LF/CRLF and trailing spaces/tabs after an integer. `save` takes the same
schema, validates values, and writes one complete text payload using the
module's existing file API. Saving replaces the listed file's contents; it
does not preserve comments or unlisted keys and does not add atomic replacement.
The schema's text capacity includes the NUL terminator and may be up to 256
bytes. Config files use plain-text `key=value` lines, not JSON. Existing
modules do not have to opt in or rebuild.

Run the standalone host test from the repository root:

```sh
cc -std=c11 -Wall -Wextra -Werror -I sdk -I patch sdk/tests/test_config_compat.c -o /tmp/pilot-config-test
/tmp/pilot-config-test
```
