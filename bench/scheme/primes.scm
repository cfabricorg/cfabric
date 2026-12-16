(define (isprime n d)
  (if (< n 2) 0
      (if (< n (* d d)) 1
          (if (< (remainder n d) 1) 0 (isprime n (+ d 1))))))
(define (nextprime n) (if (= (isprime n 2) 1) n (nextprime (+ n 1))))
(define (sumprimes count cand acc)
  (if (< count 1) acc
      (let ((p (nextprime cand))) (sumprimes (- count 1) (+ p 1) (+ acc p)))))
(display (sumprimes 100 2 0)) (newline)
