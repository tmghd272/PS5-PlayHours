/* Puts the icon and the web page into the ELF. Paths are from the repository root. */
    .section .rodata
    .global ICON_PNG
ICON_PNG:
    .incbin "assets/icon.png"
    .global ICON_PNG_END
ICON_PNG_END:
    .global PAGE
PAGE:
    .incbin "web/index.html"
    .byte 0
