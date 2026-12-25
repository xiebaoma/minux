#include <asm/selftest.h>
#include <minux/errno.h>
#include "../acpi.h"
#include "test.h"

static void test_s5_package(void)
{
    /* Each decoy contains the same 13 bytes as a genuine Name(_S5, Package(...)). */
#define DECOY "\x08_S5_\x12\x07\x04\x0a\x03\x01\x00\x00"
    static const uint8_t aml[] =
        "\x08" "BUF0" "\x11\x10\x0a\x0d" DECOY   /* Name (BUF0, Buffer (13)) */
        "\x14\x13" "TEST" "\x00" DECOY            /* Method (TEST, 0) */
        "\x10\x12_SB_" DECOY                       /* Scope (_SB) */
        "\x10\x10\\\x00"                           /* Scope (\) */
        "\x08_S5_\x12\x07\x04\x0a\x05\x01\x00\x00";
    static const uint8_t unknown[] = "\x70" DECOY; /* Unsupported Store operand */
    static const uint8_t unresolved[] = "\x5b\x80" "SANV" "\x00" "MTHD" "\x01" DECOY;
#undef DECOY
    /* Firmware uses NameSeg references for both region operands. */
    static const uint8_t named_region[] =
        "\x08" "SANB" "\x0c\x00\x10\x00\x00"
        "\x08" "SANL" "\x0b\xb7\x01"
        "\x5b\x80" "SANV" "\x00" "SANB" "SANL"
        "\x08_S5_\x12\x07\x04\x0a\x07\x00\x00\x00";
    static const uint8_t absolute[] = "\x08\\_S5_\x12\x04\x02\x00\x01";
    static const uint8_t truncated[] = "\x08_S5_\x12\x03\x02\x01";
    static const uint8_t invalid[] = "\x08_S5_\x12\x05\x02\x01\x0a\x08";
    uint8_t a, b;

    check(x86_aml_find_s5(aml, sizeof(aml) - 1, &a, &b) && a == 5 && b == 1,
          "AML: ignore _S5 in buffers, methods and non-root scopes");
    check(x86_aml_find_s5(absolute, sizeof(absolute) - 1, &a, &b) && a == 0 && b == 1,
          "AML: accept an absolute _S5 with Zero and One");
    check(!x86_aml_find_s5(unknown, sizeof(unknown) - 1, &a, &b),
          "AML: do not resynchronize inside an unsupported term");
    check(x86_aml_find_s5(named_region, sizeof(named_region) - 1, &a, &b) && a == 7 && b == 0,
          "AML: find _S5 after an OperationRegion with named offset and length");
    check(!x86_aml_find_s5(unresolved, sizeof(unresolved) - 1, &a, &b),
          "AML: stop at an unresolved region operand");
    check(!x86_aml_find_s5(aml, sizeof(aml) - 2, &a, &b) &&
          !x86_aml_find_s5(truncated, sizeof(truncated) - 1, &a, &b),
          "AML: reject truncated scopes and missing sleep types");
    check(!x86_aml_find_s5(invalid, sizeof(invalid) - 1, &a, &b),
          "AML: reject sleep types wider than three bits");
}

void test_x86_power(void)
{
    volatile uint16_t pm1 = 0;
    struct x86_acpi_platform platform = {
        .pm1a_cnt = {.valid = true, .is_mmio = true, .mmio = &pm1},
    };

    test_s5_package();
    check(x86_acpi_prepare_power_off(&platform) == -ENOTSUP,
          "ACPI: reject poweroff without _S5");
    platform.has_poweroff = true;
    check(x86_acpi_prepare_power_off(&platform) == -ENOTSUP,
          "ACPI: reject legacy mode without an enable command");
    x86_acpi_power_off(&platform);
    check(pm1 == 0, "ACPI: never set SLP_EN in legacy mode");
    pm1 = 1;
    check(!x86_acpi_prepare_power_off(&platform) && pm1 == 1,
          "ACPI: preflight in ACPI mode leaves PM1 unchanged");
}
