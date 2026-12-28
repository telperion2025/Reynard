* SEEK tells upper from lower case, and finds by the start of the key
USE people
INDEX ON name TAG byname
SEEK "alice"
? FOUND(), EOF()
SEEK "Al"
? FOUND(), TRIM(name)
SET EXACT ON
SEEK "Al"
? FOUND()
SEEK "Alice"
? FOUND(), TRIM(name)
