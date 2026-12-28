#!/bin/bash
set -eu
umask 077
mkdir -p guest/{lib64,proc,dev,tmp}
gcc -O2 -Wall -Werror init.c -o guest/init
cp actor densevm guest/
cp lib/* guest/lib64/
cp /boot/vmlinuz-$(uname -r) kernel
(cd guest && find . -print0 | cpio --quiet --null -o -H newc) | gzip -1 > ram.gz
sha256sum kernel ram.gz
