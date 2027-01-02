#!/bin/sh
# Add two vectors on a GPU of another computer, with nothing but files: compile a kernel, run it, and compare the result.
# usage: vec_add.sh <where the GPU is mounted, such as /mnt/gpu0>
set -eu

gpu=${1:?usage: vec_add.sh <where the GPU is mounted>}
count=65536
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# A context on the GPU. It ends when its last descriptor is closed, also if this script is killed
exec 3< "$gpu/clone"
read -r number <&3
context=$gpu/ctx/$number
exec 4<> "$context/ctl"
ask() { # <command>: the answer is in $value
	printf '%s\n' "$1" >&4
	read -r is value <&4
	[ "$is" = ok ] || { echo "$1: $value" >&2; exit 1; }
}

sed -n 's/^name: /GPU: /p' "$gpu/info"

# Numbers for both vectors: random ones, of 32 bits
head -c $((4 * count)) /dev/urandom > "$work/a"
head -c $((4 * count)) /dev/urandom > "$work/b"
ask "alloc $((4 * count))"; a=$value
ask "alloc $((4 * count))"; b=$value
ask "alloc $((4 * count))"; c=$value
cat "$work/a" > "$context/mem/$a"
cat "$work/b" > "$context/mem/$b"

ask prog; program=$value
cat > "$context/prog/$program/source" <<'END'
kernel void vec_add(global const uint* a, global const uint* b, global uint* c) {
	size_t i = get_global_id(0);
	c[i] = a[i] + b[i];
}
END
echo 'format=opencl-c' > "$context/prog/$program/build" || { cat "$context/prog/$program/log" >&2; exit 1; }

echo "dispatch $program vec_add $count --args buf:$a buf:$b buf:$c" > "$context/queue/0/ctl"
# This waits for the kernel. "sync <file>" does not do that everywhere
dd if=/dev/null of="$context/queue/0/submit" conv=notrunc,fsync status=none || { cat "$context/status" >&2; exit 1; }
cat "$context/mem/$c" > "$work/c"

# The processor does the same. Numbers of 32 bits are exact in awk
numbers() { od -An -v -tu4 -w4 "$1"; }
numbers "$work/a" > "$work/a.txt"
numbers "$work/b" > "$work/b.txt"
numbers "$work/c" | paste "$work/a.txt" "$work/b.txt" - |
	awk -v count=$count '
		($1 + $2) % 4294967296 != $3 { print "wrong at " NR - 1 ": " $1 " + " $2 " is not " $3; wrong = 1; exit 1 }
		END { if (wrong || NR != count) { exit 1 } print count " sums are right" }'
