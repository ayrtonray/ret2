# cstyle.awk - suckless rules that compilers and clang-format do not cover.
# Strings and comments are blanked first so their contents never match.
function bad(msg) { printf "%s:%d: %s\n", FILENAME, FNR, msg; err = 1 }
function strip(s,    out, c, d, i, n, q) {
	n = length(s)
	q = ""
	for (i = 1; i <= n; i++) {
		c = substr(s, i, 1)
		d = substr(s, i, 2)
		if (incomment) {
			if (d == "*/") { incomment = 0; i++ }
		} else if (q != "") {
			if (c == "\\") i++
			else if (c == q) { q = ""; out = out c }
		} else if (d == "/*") {
			incomment = 1; i++; out = out " "
		} else if (d == "//") {
			bad("use /* */ comments, not //")
			return out
		} else {
			if (c == "\"" || c == "'") q = c
			out = out c
		}
	}
	return out
}
FNR == 1 { incomment = 0; start = 0 }
{
	code = strip($0)
	if (match(code, /(^|[^A-Za-z0-9_])(gets|strcpy|strcat|sprintf|vsprintf|strtok|atoi|atol|atof|alloca|system|popen|setjmp|longjmp)[ \t]*\(/))
		bad("banned function: " substr(code, RSTART, RLENGTH) ")")
	if (code ~ /^[ \t]*#[ \t]*pragma/ && code !~ /pragma[ \t]+once/)
		bad("no pragmas (they can silence diagnostics)")
	if (code ~ /^[ \t]*#[ \t]*pragma[ \t]+once/)
		bad("use include guards, not #pragma once")
	if (code ~ /__attribute__|__extension__|_Generic/)
		bad("no compiler extensions or _Generic")
	if (code ~ /^\{/) start = FNR
	if (code ~ /^\}/ && start) {
		if (FNR - start - 1 > 60)
			bad("function body is " (FNR - start - 1) " lines, limit 60; split it")
		start = 0
	}
	if (FNR == 1001) bad("file is over 1000 lines; split it")
}
END { exit err }
