#!/bin/sh
set -e
CXX=${CXX:-g++}
$CXX -static -O2 -std=c++17 -o temp_charge_boost src.cpp
strip temp_charge_boost 2>/dev/null || true
ls -l temp_charge_boost
md5sum temp_charge_boost
