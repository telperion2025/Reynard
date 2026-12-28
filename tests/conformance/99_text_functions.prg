* characters, not bytes
? LEN("é"), LEFT("éàb", 2), RIGHT("aéb", 2), SUBSTR("aéb", 2, 1), AT("b", "éb")
? UPPER("éж"), LOWER("ÀŽ"), PROPER("élan vital")
? PADL("é", 3, "·"), PADR("é", 3, "·"), STUFF("éab", 2, 1, "X"), LIKE("?b", "éb")
? TRIM("  a ") + "|", LTRIM("  a ") + "|", ALLTRIM("  a ") + "|"
? ISALPHA("a1"), ISALPHA("1a"), ISDIGIT("1a"), ISDIGIT("a1")
* STR: no decimals unless asked for; decimals give way before asterisks do
? "[" + STR(-5) + "]", "[" + STR(3.7) + "]", STR(12345, 3), STR(3.14159, 5, 4), STR(-0.4, 2)
