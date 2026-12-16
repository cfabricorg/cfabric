(define loop (lambda (i acc)
  (if (< 20 i) acc (loop (+ i 1) (+ acc (* i i))))))
(loop 1 0)
