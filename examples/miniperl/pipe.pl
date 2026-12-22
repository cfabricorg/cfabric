# Run one command directly, then consume another command's output as bytes.
extern sub system($command: str) -> i32;
extern sub popen($command: str, $mode: str) -> ptr;
extern sub fgetc($pipe: ptr) -> i32;
extern sub putchar($ch: i32) -> i32;
extern sub pclose($pipe: ptr) -> i32;

if (system("echo direct") != 0) { die "Command failed\n"; }
my $pipe = popen("printf captured", "r");
if (!$pipe) { die "Cannot open pipe\n"; }
my $n = 0;
while (1) {
    my $c = fgetc($pipe);
    if ($c < 0) { last; }
    putchar($c);
    $n++;
}
print "\nBytes: ", $n, "\n";
exit pclose($pipe);
