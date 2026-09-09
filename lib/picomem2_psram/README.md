The PSRAM driver is carried from FreddyVRetro/ISA-PicoMEM commit
`02c6f5a`, `src/lib/pico_psram/psram.cpp` and `pico_psram.h`.
The original MIT license and attribution are in both files.

The only change to these two source files is the board configuration include
in `psram.cpp`: `../../psram_board.h` becomes the local `psram_board.h`.
Initialization, identification, QMI timings and control flow are preserved.
The local board configuration selects CS1 on GPIO 0 and disables the optional
heap (`PSRAM_HEAP=0`); the unused TLSF allocator is not included.

`src/hw/psram_qmi.cpp` supplies PicoGraph's PSRAM API, uses the driver's
uncached/untranslated alias, and serializes access from the two cores in
16-byte chunks. It calls `setup_psram(false, 0)` before core 1 starts.
