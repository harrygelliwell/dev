(sleep "$1"; for i in {0..12}; do
        freq=$((i * 200));
        ffplay -nodisp -autoexit -f lavfi "sine=frequency=$freq:duration=0.45,afade=t=in:ss=0:d=0.01,afade=t=out:st=0.35:d=0.01" > /dev/null 2>&1;
        sleep 0.1;
done;) & disown
