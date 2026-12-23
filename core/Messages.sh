#!/usr/bin/env bash

$XGETTEXT `find . -name '*.cpp' -o -name '*.mm'` -o $podir/kdeconnect-core.pot
