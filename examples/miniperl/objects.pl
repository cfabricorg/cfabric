package Counter;

sub new {
    my ($class, $start) = @_;
    return bless { value => $start }, $class;
}

sub add {
    my ($self, $amount) = @_;
    $self->{value} += $amount;
    return $self;
}

sub value {
    my $self = shift;
    return $self->{value};
}

package DoubleCounter;
our @ISA = ("Counter");

sub add {
    my ($self, $amount) = @_;
    $self->{value} += 2 * $amount;
    return $self;
}

package main;

my @counters = (Counter->new(10), DoubleCounter->new(10));
for my $counter (@counters) {
    print ref($counter), " ", $counter->add(3)->value(), "\n";
}
