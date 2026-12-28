* 107: forms of REPLACE, SCATTER and GATHER that FoxPro programs use, and
* text with zero bytes in it
SET TALK OFF
USE people
REPLACE name WITH "Xavier" FOR RECNO() = 2
COUNT FOR name = "Xavier" TO n
? n
REPLACE name WITH TRIM(name) + "!" ALL
COUNT FOR "!" $ name TO n
? n = RECCOUNT()
GO 2
SCATTER TO a
? TRIM(a[1])
a[1] = "Yves"
GATHER FROM a
? TRIM(name)
SCATTER MEMVAR MEMO
? TRIM(m.name)
SCATTER TO b BLANK
? EMPTY(b[1])
z = CHR(27) + CHR(0) + "x" + CHR(0)
y = z
? LEN(y), ASC(SUBSTR(y, 3, 1)), LEN(y + z), STRTRAN(y, CHR(0), "0") == CHR(27) + "0x0"
