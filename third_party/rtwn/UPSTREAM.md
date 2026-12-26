# Realtek RTL8821AU tables

`r21a_priv.h`, the RTL8821AU's MAC, baseband, gain and RF initialization
tables, unmodified from FreeBSD's `sys/dev/rtwn/rtl8821a/r21a_priv.h`
(BSD-2-Clause, notice in the file). SOS2's driver (`boards/pc/rtl8821au.c`)
follows FreeBSD's rtwn hardware initialization, register and descriptor
definitions, primarily `rtl8821a/r21a_{init,chan,rom}.c`,
`rtl8812a/r12a_{init,chan,rf}.c`, `rtl8192c/r92c_init.c`, `if_rtwn.c` and
`if_rtwn_efuse.c`:
https://github.com/freebsd/freebsd-src/tree/a6985aacee347b3de934bbcd9f53be06a9769b18/sys/dev/rtwn

    /*	$OpenBSD: if_urtwn.c,v 1.16 2011/02/10 17:26:40 jakemsr Exp $	*/

    /*-
     * Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
     * Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
     * Copyright (c) 2015-2016 Andriy Voskoboinyk <avos@FreeBSD.org>
     *
     * Permission to use, copy, modify, and distribute this software for any
     * purpose with or without fee is hereby granted, provided that the above
     * copyright notice and this permission notice appear in all copies.
     *
     * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
     * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
     * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
     * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
     * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
     * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
     * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
     */
