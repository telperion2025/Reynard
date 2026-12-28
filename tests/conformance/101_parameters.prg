glob = "orig"
a = "caller"
DO addone WITH 7
? "back", a, glob
? f1(2), f2(3), f3()
DO nopar
DO WHILE .T.
  IF f1(1) = 2
    EXIT
  ENDIF
ENDDO
? "loop ok"
PROCEDURE addone
* PARAMETERS may follow a comment
PARAMETERS z
PRIVATE a
a = z + 1
glob = "changed"
? "addone", a
FUNCTION f1
PARAMETERS n
RETURN n * 2
FUNCTION f2(n)
n = n + 1
RETURN n
FUNCTION f3
* no RETURN: .T.
x = 1
PROCEDURE nopar
? "nopar"
