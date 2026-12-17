; The native optimizer turns this recursion into an accumulator loop.
; Verilog uses an explicit stack for recursive calls.
(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))
(fact 5)
