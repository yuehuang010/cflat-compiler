// C++ classes for the brace-field function-value refusal legs (err_function_value_into_brace_field).
struct FnfieldConv { int v; FnfieldConv() : v(1) {} FnfieldConv(int (*f)(int)) : v(f(3)) {} };
struct FnfieldNoConv { int v = 5; };
