; Rule 110 over a 16-cell tape for 8 generations, checksummed per row.
(define cells (make-vector 16))
(define nxt (make-vector 16))
(define bit (lambda (l c r)
  (& (>> 110 (| (<< l 2) (| (<< c 1) r))) 1)))
(define clear (lambda (i)
  (if (< i 0) 0
    (let ((z (vector-set! cells i 0))) (clear (- i 1))))))
(define step (lambda (i)
  (if (< i 0) 0
    (let ((l (if (< 0 i) (vector-ref cells (- i 1)) 0))
          (c (vector-ref cells i))
          (r (if (< (+ i 1) 16) (vector-ref cells (+ i 1)) 0)))
      (let ((z (vector-set! nxt i (bit l c r))))
        (if (< i 1) 0 (step (- i 1))))))))
(define copy (lambda (i)
  (if (< i 0) 0
    (let ((z (vector-set! cells i (vector-ref nxt i)))) (copy (- i 1))))))
(define hashrow (lambda (i acc)
  (if (< i 0) acc
    (hashrow (- i 1) (% (+ (* acc 31) (vector-ref cells i)) 65521)))))
(define run (lambda (g acc)
  (if (< g 1) acc
    (let ((z (step 15)))
      (let ((z2 (copy 15)))
        (run (- g 1) (% (+ (* acc 31) (hashrow 15 0)) 65521)))))))
(clear 15)
(vector-set! cells 14 1)
(run 8 0)
