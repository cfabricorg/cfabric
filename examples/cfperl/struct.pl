# Read the first two fields of C's struct lconv, borrowed from libc.
extern struct Locale {
    decimal_point: str;
    thousands_sep: str;
};
extern sub localeconv() -> ptr<Locale>;
extern sub system($je: str) -> str;

my $locale = localeconv();
if ($locale) {
    print "Decimal point: ", $locale->decimal_point, "\n";
}
system("uname -a");
