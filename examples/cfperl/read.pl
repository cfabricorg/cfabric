while(<STDIN>) {
	print "YOU WON" if (/win/);
	print "echo " . $_;
}
