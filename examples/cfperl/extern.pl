=begin cfabric

# Borrow C strings and pass an opaque directory handle back to libc.
extern sub strlen($text: str) -> u64;
extern sub puts($text: str) -> i32;
extern sub opendir($path: str) -> ptr;
extern sub closedir($dir: ptr) -> i32;

# Borrow the first two fields of libc's struct lconv.
extern struct Locale {
    decimal_point: str;
    thousands_sep: str;
};
extern sub localeconv() -> ptr<Locale>;

my $dir = opendir(".");
if (!$dir) { die "Cannot open current directory\n"; }
my $message = "directory opened";
puts($message);
print "Length: ", strlen($message), "\n";
closedir($dir);
my $locale = localeconv();
if ($locale) { print "Decimal point: ", $locale->decimal_point, "\n"; }
__END__

=end cfabric

=cut

# The same operations using Perl's directory functions and POSIX module.
use POSIX qw(localeconv);
opendir my $dir, "." or die "Cannot open current directory\n";
my $message = "directory opened";
print $message, "\nLength: ", length($message), "\n";
closedir $dir;
print "Decimal point: ", localeconv()->{decimal_point}, "\n";
