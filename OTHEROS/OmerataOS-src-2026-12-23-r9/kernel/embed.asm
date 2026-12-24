; ---------------------------------------------------------------------------
;  Data blobs baked into the kernel image.  They are the emergency kit: if the
;  ext4 rootfs cannot be reached on a machine (USB-only boot, AHCI disk, no
;  /system), the desktop still paints the glacier wallpaper and still renders
;  Chinese instead of a wall of blanks.
; ---------------------------------------------------------------------------
section .rodata
global embed_cjk_start
global embed_cjk_end

embed_cjk_start: incbin "embed_cjk.bin"
embed_cjk_end:

; OmerataOS boot logo: RLE-encoded RGBA copied from kernel/bootlogo.png by
; tools/mklogo.py (transparent pixels stay transparent over the boot backdrop).
global embed_logo_start
global embed_logo_end

embed_logo_start: incbin "embed_logo.bin"
embed_logo_end:

