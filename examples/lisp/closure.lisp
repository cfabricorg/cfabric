; A closure over a frame. The compiler copies x into the VM's environment and
; the value carries the offset, so two adders made by the same lambda keep two
; different x's: this is 4 + 5 = 9, not 4 + 4.
(define make-adder (lambda (x) (lambda (y) (+ x y))))
(define add3 (make-adder 3))
(define add4 (make-adder 4))
(+ (add3 1) (add4 1))
