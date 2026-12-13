PROGRAM sum_sq
    IMPLICIT NONE
    INTEGER :: i, acc
    acc = 0
    DO i = 1, 10
        acc = acc + i * i
    END DO
    PRINT *, acc
END PROGRAM sum_sq
