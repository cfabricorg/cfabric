; Sum of squares 1..1000.
(define sumsq (lambda (n) (if (< n 1) 0 (+ (* n n) (sumsq (- n 1))))))
(sumsq 1000)
