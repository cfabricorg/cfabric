; Factorial, recursively. The compiler turns this into bytecode at compile
; time; the evaluator is cfrt_lisp_vm, so the same words run natively and in
; the generated Verilog.
(define fact (lambda (n) (if (< n 2) 1 (* n (fact (- n 1))))))
(fact 5)
