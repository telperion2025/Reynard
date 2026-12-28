* the right side of = decides how much is compared; NOT binds looser than =
? "abcd" = "abc", "abc" = "abcd", "abc" = "", "" = "abc", "abc " = "abc", "abc" # "ab"
SET EXACT ON
? "abcd" = "abc", "abc" = "", "abc" = "abc ", "abc " = "abc", "" = "  "
? INLIST("ab ", "x", "ab"), INLIST("abc", "ab")
SET EXACT OFF
? INLIST("abc", "ab"), INLIST(3, 1, 2, 3), INLIST(5, 1, 2, 3)
? NOT 1 = 2, !1 = 1, .NOT. "a" = "b" .AND. .T., 2 <> 3, 2 != 2
* MOD takes the sign of the divisor
? MOD(-7, 3), MOD(7, -3), -7 % 3, MOD(-6, 3), MOD(7, 3)
* - moves the blanks to the end
? "a  " - "b" + "|", "a  " + "b" + "|"
? EMPTY("  "), EMPTY(""), EMPTY("x "), EMPTY(0), EMPTY({}), EMPTY(.F.)
