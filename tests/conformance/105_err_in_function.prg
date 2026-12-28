* the message names the line in the function, not the call
? "start"
? bad(1)
? "not reached"
FUNCTION bad
PARAMETERS q
RETURN q + nosuchvar
