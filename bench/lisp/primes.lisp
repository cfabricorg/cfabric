; Sum of the first 100 primes, by trial division.
(define isprime (lambda (n d)
  (if (< n 2) 0
    (if (< n (* d d)) 1
      (if (< (% n d) 1) 0 (isprime n (+ d 1)))))))
(define nextprime (lambda (n) (if (isprime n 2) n (nextprime (+ n 1)))))
(define sumprimes (lambda (count cand acc)
  (if (< count 1) acc
    (let ((p (nextprime cand))) (sumprimes (- count 1) (+ p 1) (+ acc p))))))
(sumprimes 100 2 0)
