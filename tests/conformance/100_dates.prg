? DOW({^2000-01-01}), CDOW({^2000-01-01}), DOW({^2026-12-28}), CDOW({^2026-12-28})
? {^2020-01-31} + 1, 1 + {^2020-01-31}, {^2020-03-01} - {^2020-02-01}, {^2020-03-01} - 1
? GOMONTH({^2020-01-31}, 1), GOMONTH({^2020-03-31}, -1)
* a date that is not one is empty, and empty dates harm nothing
? EMPTY(CTOD("13/45/99")), EMPTY(CTOD("junk")), EMPTY({}), DOW({}), "[" + CDOW({}) + "]"
? "[" + DTOS({}) + "]", YEAR({}), MONTH({}), DAY({}), DTOS({^2020-02-29})
