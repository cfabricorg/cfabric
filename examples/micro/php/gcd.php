<?php
function sum_sq($n) {
    $acc = 0;
    $i = 1;
    while ($i <= $n) {
        $acc += $i * $i;
        $i = $i + 1;
    }
    return $acc;
}

function main() {
    echo sum_sq(10);
    return 0;
}
?>
