/* The modem owns this entire SRAM bank while adctrig runs. Heap reservation
 * alone does not prevent a future firmware's static sections growing into it. */
ASSERT(_iram_end <= 0x40820000, "C5 RF dump overlaps IRAM")
ASSERT(_data_end <= 0x40820000, "C5 RF dump overlaps data")
ASSERT(_bss_end <= 0x40820000, "C5 RF dump overlaps BSS")
/* Spectrum workspace (spectrum.c) in the upper quarter of the dump bank: above
 * ordinary spectrum snapshots. NSPEC saves/restores it around each long RF
 * capture, whose valid IQ ends below this slot. SPEC rebuilds it per run. */
SECTIONS {
    .c5_spectrum 0x40838000 (NOLOAD) : ALIGN(16) {
        _c5_spectrum_start = .;
        *(.c5_spectrum)
        _c5_spectrum_end = .;
    }
}
ASSERT(SIZEOF(.c5_spectrum) <= 0x8000, "C5 spectrum workspace exceeds reserved bank slot")
