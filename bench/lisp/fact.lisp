; Factorial of 12 in recursive form: the same kernel as bench/c/fact.c,
; bench/scheme/fact.scm and bench/swift/fact.swift.
(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))
(fact 12)
