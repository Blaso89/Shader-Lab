#include "diag_shader_pair_config.h"

int main() {
    using d3d12on11::diag_config::ParseDiagAuditCap;
    using d3d12on11::diag_config::ParseDiagTargetTrio;

    uint64_t vs = 0;
    uint64_t ps0 = 0;
    uint64_t ps1 = 0;
    if (!ParseDiagTargetTrio(
            "20e0826b236597a1:44b0a992c2304254:d77600bde0076c33", vs, ps0, ps1))
        return 1;
    if (vs != 0x20e0826b236597a1ULL ||
        ps0 != 0x44b0a992c2304254ULL ||
        ps1 != 0xd77600bde0076c33ULL)
        return 2;

    const uint64_t originalVs = vs;
    const uint64_t originalPs0 = ps0;
    const uint64_t originalPs1 = ps1;
    if (ParseDiagTargetTrio("1:2", vs, ps0, ps1) ||
        ParseDiagTargetTrio("1:2:3:4", vs, ps0, ps1) ||
        ParseDiagTargetTrio("1:2:xyz", vs, ps0, ps1) ||
        vs != originalVs || ps0 != originalPs0 || ps1 != originalPs1)
        return 3;

    UINT cap = 0;
    if (!ParseDiagAuditCap("1", cap) || cap != 1) return 4;
    if (!ParseDiagAuditCap("4096", cap) || cap != 4096) return 5;

    cap = 77;
    if (ParseDiagAuditCap("", cap) ||
        ParseDiagAuditCap("0", cap) ||
        ParseDiagAuditCap("4097", cap) ||
        ParseDiagAuditCap("-1", cap) ||
        ParseDiagAuditCap("12x", cap) ||
        ParseDiagAuditCap("18446744073709551616", cap) ||
        cap != 77)
        return 6;

    return 0;
}
