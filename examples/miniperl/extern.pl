=begin cfabric

# Borrow C strings and pass an opaque directory handle back to libc.
extern sub strlen($text: str) -> u64;
extern sub puts($text: str) -> i32;
extern sub opendir($path: str) -> ptr;
extern sub closedir($dir: ptr) -> i32;
extern sub system($cmd: str) -> i32;

my $dir = opendir(".");
if (!$dir) { die "Cannot open current directory\n"; }
my $message = "directory opened";
puts($message);
print "Length: ", strlen($message), "\n";
exit closedir($dir);
system("uname -a");
__END__

=end cfabric

=cut

# Stock Perl uses its built-ins in place of the C functions above.
opendir my $dir, "." or die "Cannot open current directory\n";
my $message = "directory opened";
print $message, "\nLength: ", length($message), "\n";
closedir $dir;
