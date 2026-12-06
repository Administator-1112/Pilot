/* Trace the AP shutter request before the sequence queue drops its caller. */
#include <sys/mman.h>
#include <errno.h>

#define SHUTTER_MODEL_REQUEST 0x02E3742Cu
#define SHUTTER_REQUEST_FIRST 0xA9B97BFDu
#define SHUTTER_TRACE_VENEER  0x01769DE4u
#define A64_ADRP_RANGE        0x100000000ull
#define LIVE_DIAL_CALL        0x02217398u

typedef void (*ShutterModelRequest)(void *model, int32_t steps, uint32_t type);
static ShutterModelRequest native_model_request;
static uint32_t shutter_model_branch;
static atomic_uint source_samples_left;
static atomic_uint angle_request_samples_left;
static atomic_uint angle_request_sequence;
static pthread_mutex_t source_install_lock = PTHREAD_MUTEX_INITIALIZER;
static int source_install_status;

static void trace_mapping_error(const char *stage)
{
    int error = errno;
    char line[96];
    snprintf(line, sizeof(line), "SDT AP source %s errno=%d", stage, error);
    log_line(line);
}

static void trace_model_request(void *model, int32_t steps, uint32_t type)
{
    uintptr_t ret = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    uintptr_t caller = ret >= appfw + 4u ? ret - appfw - 4u : 0;
    unsigned request_remaining = atomic_load(&angle_request_samples_left);
    while (request_remaining != 0 &&
           !atomic_compare_exchange_weak(&angle_request_samples_left, &request_remaining,
                                         request_remaining - 1u))
        ;
    if (request_remaining != 0) {
        unsigned sequence = atomic_fetch_add_explicit(&angle_request_sequence, 1u,
                                                       memory_order_relaxed) + 1u;
        unsigned sampled = atomic_load_explicit(&angle_sample, memory_order_relaxed);
        char line[144];
        snprintf(line, sizeof(line),
                 "SVA input seq=%u caller=%08llx steps=%d type=%u angle_half=%d active=%u",
                 sequence, (unsigned long long)caller, steps, type,
                 sampled ? (int)(sampled - 1u) : -1,
                 (unsigned)atomic_load_explicit(&angle_view_active, memory_order_relaxed));
        log_line(line);
    }
    if (steps != 0 && type == 0 && atomic_load_explicit(&show_angle, memory_order_relaxed)) {
        if (!atomic_load_explicit(&angle_view_active, memory_order_relaxed))
            check_refresh_hook();
        unsigned sequence = atomic_fetch_add_explicit(&coarse_request_sequence, 1u,
                                                       memory_order_relaxed) + 1u;
        int handled = queue_coarse_angle(steps, sequence, caller);
        unsigned sampled = atomic_load_explicit(&angle_sample, memory_order_relaxed);
        char line[144];
        snprintf(line, sizeof(line),
                 "SAC input caller=%08llx seq=%u steps=%d handled=%d sample_half=%d",
                 (unsigned long long)caller, sequence, steps, handled,
                 sampled ? (int)(sampled - 1u) : -1);
        log_line(line);
        if (handled)
            return;
    }
    if (atomic_load_explicit(&show_angle, memory_order_relaxed)) {
        if (!atomic_load_explicit(&angle_view_active, memory_order_relaxed))
            check_refresh_hook();
        sample_shutter_context_event();
        if (steps != 0) {
            uint32_t mode = 0;
            if (pilot->memory_read(appfw + SYSTEM_MODE, &mode, sizeof(mode)) == PILOT_STATUS_OK &&
                mode == 3u)
                coarse_clear_target();
        }
    }
    unsigned remaining = atomic_load(&source_samples_left);
    if (steps != 0) {
        while (remaining != 0 &&
               !atomic_compare_exchange_weak(&source_samples_left, &remaining, remaining - 1))
            ;
        if (remaining != 0) {
            char line[126];
            snprintf(line, sizeof(line), "SDT source caller=%08llx steps=%d type=%u",
                     (unsigned long long)caller,
                     steps, type);
            log_line(line);
        }
    }
    native_model_request(model, steps, type);
    if (atomic_load_explicit(&show_angle, memory_order_relaxed)) {
        sample_shutter_context_event();
        if (!atomic_load_explicit(&angle_view_active, memory_order_relaxed))
            check_refresh_hook();
    }
}

static void *map_trace_page(uintptr_t anchor, size_t page_size)
{
    uintptr_t page = anchor & ~(uintptr_t)0xfffu;
    uintptr_t lower = page > A64_ADRP_RANGE ? page - A64_ADRP_RANGE : page_size;
    uintptr_t upper = page + A64_ADRP_RANGE;
    uintptr_t cursor = lower;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) {
        trace_mapping_error("open maps");
        return MAP_FAILED;
    }

    unsigned gaps = 0;
    int map_error = 0;
    char entry[512];
    while (cursor < upper) {
        unsigned long start, end;
        int last = fgets(entry, sizeof(entry), maps) == NULL;
        if (last) {
            start = upper;
            end = upper;
        } else if (sscanf(entry, "%lx-%lx", &start, &end) != 2 || end <= cursor) {
            continue;
        }
        uintptr_t gap_end = start < upper ? start : upper;
        uintptr_t candidate = (cursor + page_size - 1u) & ~(uintptr_t)(page_size - 1u);
        if (candidate < gap_end && gap_end - candidate >= page_size) {
            ++gaps;
            void *map = mmap((void *)candidate, page_size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (map != MAP_FAILED) {
                uintptr_t addr = (uintptr_t)map;
                if (addr >= lower && addr < upper) {
                    fclose(maps);
                    return map;
                }
                (void)munmap(map, page_size);
            } else {
                map_error = errno;
            }
        }
        cursor = end;
        if (last)
            break;
    }
    fclose(maps);
    char line[120];
    snprintf(line, sizeof(line), "SDT AP source no usable map gaps=%u mmap_errno=%d",
             gaps, map_error);
    log_line(line);
    return MAP_FAILED;
}

static int prepare_model_trace(uintptr_t target)
{
    static const uint32_t padding[] = {0, 0, 0};
    uintptr_t veneer = appfw + SHUTTER_TRACE_VENEER;
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        trace_mapping_error("page size");
        return 0;
    }

    uint8_t *code = map_trace_page(veneer, (size_t)page_size);
    if (code == MAP_FAILED)
        return 0;

    const size_t stub_offset = 24u;
    const uint32_t original[] = {
        SHUTTER_REQUEST_FIRST, 0x58000070u, 0xD61F0200u, 0xD503201Fu,
    };
    const uint32_t observer[] = {0x58000050u, 0xD61F0200u};
    uintptr_t resume = target + sizeof(uint32_t);
    uintptr_t hook = (uintptr_t)trace_model_request;
    memcpy(code, original, sizeof(original));
    memcpy(code + sizeof(original), &resume, sizeof(resume));
    memcpy(code + stub_offset, observer, sizeof(observer));
    memcpy(code + stub_offset + sizeof(observer), &hook, sizeof(hook));
    __builtin___clear_cache((char *)code, (char *)code + 40);
    if (mprotect(code, (size_t)page_size, PROT_READ | PROT_EXEC) != 0) {
        trace_mapping_error("protect executable page");
        (void)munmap(code, (size_t)page_size);
        return 0;
    }

    /* The 12 bytes between .init and .plt are linker padding. The entry
     * branch is changed last. Keep the veneer and page for in-flight callers. */
    uintptr_t stub = (uintptr_t)code + stub_offset;
    int64_t page_delta = (int64_t)(stub >> 12) - (int64_t)(veneer >> 12);
    uint32_t imm = (uint32_t)page_delta & 0x1FFFFFu;
    const uint32_t jump[] = {
        0x90000010u | ((imm & 3u) << 29) | ((imm >> 2) << 5),
        0x91000210u | ((uint32_t)(stub & 0xfffu) << 10),
        0xD61F0200u,
    };
    PilotStatus rc = pilot->memory_patch(veneer, padding, jump, sizeof(jump));
    log_status("dial source veneer", rc);
    if (rc != PILOT_STATUS_OK) {
        (void)munmap(code, (size_t)page_size);
        return 0;
    }

    native_model_request = (ShutterModelRequest)code;
    intptr_t displacement = (intptr_t)veneer - (intptr_t)target;
    shutter_model_branch = 0x14000000u | ((uint32_t)(displacement / 4) & 0x03FFFFFFu);
    return 1;
}

static int patch_model_request(void)
{
    static const uint32_t expected[] = {
        SHUTTER_REQUEST_FIRST, 0x910003FDu, 0xF90013F5u, 0xAA0003F5u,
    };
    uintptr_t target = appfw + SHUTTER_MODEL_REQUEST;
    uint32_t actual[sizeof(expected) / sizeof(expected[0])];
    uint32_t dial_call;
    if (pilot->memory_read(target, actual, sizeof(actual)) != PILOT_STATUS_OK ||
        memcmp(actual, expected, sizeof(actual)) != 0 ||
        pilot->memory_read(appfw + LIVE_DIAL_CALL, &dial_call, sizeof(dial_call)) != PILOT_STATUS_OK ||
        dial_call != 0x94308025u) {
        log_line("SDT AP source signature mismatch");
        return 0;
    }
    if (!native_model_request && !prepare_model_trace(target))
        return 0;
    PilotStatus rc = pilot->memory_patch(target, expected, &shutter_model_branch, sizeof(uint32_t));
    log_status("dial source install", rc);
    return rc == PILOT_STATUS_OK;
}

static int install_model_observer(void)
{
    pthread_mutex_lock(&source_install_lock);
    if (!source_install_status)
        source_install_status = patch_model_request() ? 1 : -1;
    int ready = source_install_status == 1;
    pthread_mutex_unlock(&source_install_lock);
    return ready;
}
