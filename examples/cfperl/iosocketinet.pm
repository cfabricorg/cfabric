=begin cfabric

# Small loopback-only adapter. Stock Perl loads the original module below.
package IO::Socket::INET;
extern sub tcp_listen($port: i32, $backlog: i32) -> i32;
extern sub tcp_connect($port: i32) -> i32;
extern sub tcp_port($fd: i32) -> i32;
extern sub tcp_accept($fd: i32) -> i32;
extern sub tcp_send($fd: i32, $text: str) -> i32;
extern sub tcp_line($fd: i32) -> str;
extern sub tcp_close($fd: i32) -> i32;

sub new {
    my ($class, %args) = @_;
    my $fd;
    if ($args{Listen}) {
        if ($args{LocalAddr} ne '127.0.0.1') { return undef; }
        $fd = tcp_listen($args{LocalPort}, $args{Listen});
    } else {
        if ($args{PeerAddr} ne '127.0.0.1') { return undef; }
        $fd = tcp_connect($args{PeerPort});
    }
    if ($fd < 0) { return undef; }
    return bless { fd => $fd }, $class;
}

sub sockport { tcp_port($_[0]->{fd}) }

sub accept {
    my $fd = tcp_accept($_[0]->{fd});
    if ($fd < 0) { return undef; }
    return bless { fd => $fd }, __PACKAGE__;
}

sub send { tcp_send($_[0]->{fd}, $_[1]) }
sub getline { tcp_line($_[0]->{fd}) }

sub close {
    my $self = shift;
    my $fd = $self->{fd};
    $self->{fd} = -1;
    return tcp_close($fd) == 0;
}

1;
__END__

=end cfabric

=cut

use IO::Socket::INET;
1;
