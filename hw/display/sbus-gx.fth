\ SPDX-License-Identifier: GPL-2.0-or-later
\ Original fixed-mode GX console for the experimental QEMU SS-20.
\ Tokenize with: toke -o sbus-gx.fc sbus-gx.fth
fcode-version2
hex
" cgsix" device-name
" display" device-type
" Sunstorm,GX" model
my-address my-space 1000000 reg
480 encode-int " width" property
384 encode-int " height" property
480 encode-int " linebytes" property
8 encode-int " depth" property
8 encode-int " chiprev" property
1 encode-int " vmsize" property
0 encode-int " dblbuf" property
5 encode-int " interrupts" property
5 encode-int 0 encode-int encode+ " intr" property
5 encode-int " monitor-sense" property
" ISO8859-1" encode-string " character-set" property

0 value gx-fb
: gx-install  ( -- )
    gx-fb 0= if
        my-address 800000 + my-space 100000 " map-in" $call-parent to gx-fb
    then
    gx-fb to frame-buffer-adr
    gx-fb encode-int " address" property
    default-font set-font
    480 384 480 char-width / 384 char-height / fb8-install
;
: gx-remove  ( -- )
    gx-fb if
        gx-fb 100000 " map-out" $call-parent
        0 to gx-fb
    then
;
: gx-selftest  ( -- error? )
    gx-fb 0=
;
' gx-install is-install
' gx-remove is-remove
' gx-selftest is-selftest
fcode-end
