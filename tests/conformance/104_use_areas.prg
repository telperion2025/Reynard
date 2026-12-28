* USE closes the table that was open in the area
USE people
USE people30
? ALIAS(), USED("people"), SELECT()
* IN 0 is the lowest free area
USE people IN 0
? SELECT(), USED("people")
SELECT people
* a field hides the variable of the same name; m. reaches the variable
name = "variable"
? TRIM(name), m.name, m->name
