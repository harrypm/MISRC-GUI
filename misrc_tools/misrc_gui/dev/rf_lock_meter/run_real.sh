#!/bin/bash
# run_real.sh <meter.exe> <out.txt> : lock / colour metrics over harrypm's
# real-content tape captures (paths are local to his machine).
EXE=$1; OUT=$2
: > "$OUT"
run() { "$EXE" "$@" 2>/dev/null | grep -v '^file' >> "$OUT"; echo "    ^ $(basename "$1")" >> "$OUT"; echo >> "$OUT"; }
run 'E:/Gatorade Advert Tape 1996/FM RF Capture & Decoded Master/2024.08.10-04.23.58-rf-video-40msps.flac' 40000000 pal_vhs 1e9
run 'L:/From cloud/000 Demo Tapes/Munday_Demo_Tape_VHS-SP/RF Data/Munday-Walking-Around-Garden_Video_RF_DdD_40msps_16-bit.ldf' 40000000 pal_vhs 1e9
run 'E:/Chrome Dump/2024-2025 Downlaods/sony_slvn71-sample.flac' 40000000 ntsc_vhs 1e9
run 'E:/Chrome Dump/2024-2025 Downlaods/panasonic_ag2570-sample.flac' 40000000 ntsc_vhs 1e9
run 'L:/000 RF Captures & Decode Stuff/Diamler_Chrysler_NTSC_SP/Diamler_Chrysler_NTSC_SP_Tape_03_video_rf_20msps.flac' 20000000 ntsc_vhs 1e9
run 'L:/000 RF Captures & Decode Stuff/Tape_Decoding_Ref_Snips/NTSC/2024.09.12-19.05.13-rf-video-40msps-8-bit.flac' 40000000 ntsc_vhs 240 150
echo DONE >> "$OUT"
