# Point -I at the lib directory of the Term-Table distribution.
use strict;
use warnings;
use Term::Table::Spacer;

my $space = Term::Table::Spacer->new();
print ref($space), " width ", $space->width(), "\n";
