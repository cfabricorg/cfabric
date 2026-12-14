(define (gcd a b) (if (< b 1) a (gcd b (remainder a b))))
(define (sumgcd i acc) (if (< i 1) acc (sumgcd (- i 1) (+ acc (gcd i 123456)))))
(display (sumgcd 4000 0)) (newline)
