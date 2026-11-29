#ifndef CERULIA_ACPI_HANDOFF_H
#define CERULIA_ACPI_HANDOFF_H

/* The UEFI loader copies the RSDP into the unused portion of the handoff
 * page. Legacy BIOS never publishes this record. Little-endian fields. */
#define ACPI_HANDOFF_PHYS  0x5040u
#define ACPI_HANDOFF_MAGIC 0x50445352u /* "RSDP" */
#define ACPI_HANDOFF_MAX   128u

typedef struct {
    unsigned int magic;
    unsigned int length;
    unsigned char rsdp[ACPI_HANDOFF_MAX];
} acpi_handoff_t;

_Static_assert(sizeof(acpi_handoff_t) == 136, "ACPI handoff layout");
#endif
