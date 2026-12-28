* arrays in round brackets, ?? on the line of ?, variables named like commands
DIMENSION a(3), t[2, 3]
DECLARE b(2)
a(1) = 10
a[2] = a(1) + 1
STORE 7 TO a(3), b(1), b[2], c
? a(1), a(2), a[3], b(1), b(2), c
FOR i = 1 TO 2
   FOR j = 1 TO 3
      t(i, j) = i * 10 + j
   ENDFOR
ENDFOR
? t(2, 3), t[1, 2], t(5)
m.a(2) = 5
? m.a(2), a(a(2) - 4)
IF (a(1)) = 10
   ? "ten"
ENDIF
* new elements, all elements at once, and growing an array
DIMENSION f(2)
? f(1), NOT f(2)
f = 3
? f(1), f(2)
STORE "s" TO f
DIMENSION f(3)
? f(1), f(2), f(3)
DIMENSION g(2, 2)
ACOPY(t, g, 3, 4)
? g(1, 1), g(2, 2)
* a user function and an array side by side
? twice(a(1))
PUBLIC ARRAY p(2)
p(2) = "pub"
? p(2)
* the line goes on
? "one"
?? " two"
?? " three"
? "next"
?
? "after a blank line"
FOR i = 1 TO 3
   ?? i
ENDFOR
* names of commands
total = 5
count = total + 1
sum = count + 1
text = "text"
list = "list"
? total, count, sum, text, list
DIMENSION index(2)
index(1) = "i"
? index(1)
ON ERROR DO oops
a(4) = 1
? a(0)
DIMENSION a(0)
ON ERROR
m.text = "m"
? text, "end"

PROCEDURE twice
PARAMETERS n
RETURN n * 2

PROCEDURE oops
? "error:", MESSAGE()
RETURN
