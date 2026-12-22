# codes.pl -- "Hello, world" decoded from an array of character codes.
# A nod to obfuscated-contest style: the text lives in numbers, not strings.
my @code;
push @code, 72;
push @code, 101;
push @code, 108;
push @code, 108;
push @code, 111;
push @code, 44;
push @code, 32;
push @code, 119;
push @code, 111;
push @code, 114;
push @code, 108;
push @code, 100;
my $out = "";
for my $c (@code) {
    if ($c == 72) { $out .= "H"; }
    elsif ($c == 101) { $out .= "e"; }
    elsif ($c == 108) { $out .= "l"; }
    elsif ($c == 111) { $out .= "o"; }
    elsif ($c == 44) { $out .= ","; }
    elsif ($c == 32) { $out .= " "; }
    elsif ($c == 119) { $out .= "w"; }
    elsif ($c == 114) { $out .= "r"; }
    elsif ($c == 100) { $out .= "d"; }
    else { $out .= "?"; }
}
print $out;
print "\n";
