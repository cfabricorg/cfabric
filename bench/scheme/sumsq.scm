(define (sumsq n) (if (< n 1) 0 (+ (* n n) (sumsq (- n 1)))))
(display (sumsq 1000)) (newline)
