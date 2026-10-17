arg=${1:-3}
freq=${2:-500}
ffplay -nodisp -autoexit -f lavfi "sine=frequency=$freq:duration=$arg" > /dev/null 2>&1
