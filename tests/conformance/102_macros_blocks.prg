* & is expanded each time a line runs, also in loops and block headers
FOR i = 1 TO 2
  c = "? 'v" + STR(i, 1) + "'"
  &c
ENDFOR
x = 5 && a comment with &nothing
cond = "x = 5"
IF .F.
ELSEIF &cond
  ? "elseif"
ENDIF
DO CASE
CASE x = 4 AND &cond
  ? "wrong"
CASE &cond
  ? "case"
ENDCASE
DO WHILE &cond
  x = x + 1
  z = "? x"
  &z
ENDDO
t = "peo"
USE &t.ple
? ALIAS()
? "a&b", 'x&&y'
