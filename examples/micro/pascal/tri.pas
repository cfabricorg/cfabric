program tri;
var
    i: integer;
    acc: integer;
begin
    acc := 0;
    for i := 1 to 10 do
        acc := acc + i * i;
    end;
    writeln(acc);
end.
