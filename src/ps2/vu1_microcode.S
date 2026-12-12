/* Build the microprogram from the VSM source instead of maintaining stale
   hand-copied machine words in C++. */
.section .rodata
.balign 16
.global noods_vu1_code_start
.global noods_vu1_code_end
noods_vu1_code_start:
.incbin "build-ps2/ps2/vu1_vtx_xform.bin"
noods_vu1_code_end:
.balign 16
