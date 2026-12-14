; Sum of gcd(i, 123456) over i = 1..4000, exercising division.
(define gcd (lambda (a b) (if (< b 1) a (gcd b (% a b)))))
(define sumgcd (lambda (i acc) (if (< i 1) acc (sumgcd (- i 1) (+ acc (gcd i 123456))))))
(sumgcd 4000 0)
