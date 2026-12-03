#define CP_ULUT_NAME_VA 0x015BF3E0ULL

static int log_cp_lut_payload(const PilotApi *api, uint64_t base, const struct diag_snap *snap)
{
    const PilotCpMemApi *cp = api->cp_mem;
    uint32_t seq_before, seq_after;
    uint8_t raw_name[48];
    char name[49];
    char line[256];

    if (cp->read(CP_ULUT_SEQ_VA, &seq_before, sizeof(seq_before)) != PILOT_STATUS_OK ||
        seq_before != snap->ulut_seq)
        return 0;

    memset(raw_name, 0, sizeof(raw_name));
    name[0] = '\0';
    if (cp->read(CP_ULUT_NAME_VA, raw_name, sizeof(raw_name)) == PILOT_STATUS_OK) {
        size_t n = 0;
        for (size_t i = 0; i < sizeof(raw_name) && raw_name[i] != 0u; ++i) {
            uint8_t c = raw_name[i];
            name[n++] = (c >= 0x20u && c <= 0x7Eu && c != '"') ? (char)c : '_';
        }
        name[n] = '\0';
    }
    if (name[0] == '\0')
        strcpy(name, "-");

    if (cp->read(CP_ULUT_SEQ_VA, &seq_after, sizeof(seq_after)) != PILOT_STATUS_OK ||
        seq_after != seq_before || read_ap_u32(api, base, APPFW_PP_VAL_OFF) != snap->pp)
        return 0;

    snprintf(line, sizeof(line),
             "PPLUT_DIAG_PAYLOAD pp=%u slot=%u seq=%u name=\"%s\"",
             snap->pp, snap->slots[snap->pp - 12u], seq_after, name);
    pm_emit_log(api, line);
    return 1;
}
