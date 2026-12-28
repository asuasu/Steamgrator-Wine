/* ld -r: one block of data and one of bss, so a copy can go back to its first state for the next program */
SECTIONS
{
    .data.rel.ro.hzinstance : { *(.data.rel.ro .data.rel.ro.*) }
    .data.hzinstance : ALIGN(16) { hz_instance_data = .; *(.data .data.*) . = ALIGN(16); hz_instance_data_end = .; }
    .bss.hzinstance (NOLOAD) : ALIGN(16) { hz_instance_bss = .; *(.bss .bss.*) *(COMMON) . = ALIGN(16); hz_instance_bss_end = .; }
}
