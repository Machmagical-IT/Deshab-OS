section .rodata
global ap_blob_start
global ap_blob_end
ap_blob_start:
    incbin "build/ap.bin"
ap_blob_end:
