# A local TCP round trip. Let the OS choose an available port.
require "iosocketinet.pm";
my $server = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0, Listen => 1);
unless ($server) { die "listen failed\n"; }
my $client = IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $server->sockport());
unless ($client) { die "connect failed\n"; }
my $peer = $server->accept();
unless ($peer) { die "accept failed\n"; }

my $message = "hello\n";
unless ($client->send($message) == length($message)) { die "send failed\n"; }
my $line = $peer->getline();
unless (defined($line)) { die "read failed\n"; }
my $reply = "echo: " . $line;
unless ($peer->send($reply) == length($reply)) { die "reply failed\n"; }
my $echo = $client->getline();
if ($echo ne $reply) { die "unexpected reply\n"; }
print $echo;
$peer->close();
$client->close();
$server->close();
