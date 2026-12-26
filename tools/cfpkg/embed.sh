# Quote text as adjacent C string literals, one per line.
sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$/\\n"/' "$@"
