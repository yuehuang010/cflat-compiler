# MSVC frame of ParsePostfixExpressionInner is 965 KB, so Windows nesting depth is ~9x shallower than Mac

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): Windows compiles 195 nested ternaries and 370 unary levels, far deeper than real source code.

Summary: Under MSVC, MainListener::ParsePostfixExpressionInner (MainListener_PostfixExpression.cpp, ~11.8k lines) allocates
965,320 B of stack per call; MSVC does not share slots between temporaries of disjoint scopes. Other big frames: its lambda_30
185 KB, ParseAssignmentExpression 170 KB, EmitReturnExpression 130 KB, ParseDeclaration 121 KB (dumpbin /unwindinfo).
Effect: `((x)+1)` nesting costs 2.33 MB per level on Windows vs 249 KB on Mac; a nested pointer ternary ~1.3 MB vs ~210 KB.
On the 64 MB Windows main stack that is ~28 plus-levels; on a 16 MB LSP pool thread ~7.
Found: TERNADDR r4 (box 7 run 2, 2026-10-31), PRE-EXISTING. Stopgap in TERNADDR: Windows stack headroom 4 MB, LSP pool
threads 64 MB on Windows, nesting legs sized for Windows.
Fix direction: split cold branches of ParsePostfixExpressionInner (and the next largest frames) into noinline helpers until
the Windows per-level cost is within ~2x of Mac; measure with dumpbin /unwindinfo before and after.

macOS side (box 19, STACK12M 9e1e9910c): the main thread now links with a 12 MB stack (`-Wl,-stack_size,0xC00000`),
because one `?:` level costs ~200 KB and any recursive-frame growth (TYPEOFTERN, ALIASFN3 r1) pushed test_operators' 30-deep
chains past 8 MB. err_ternary_nesting_depth's unary-minus block was deepened to 300 so it still hits the headroom guard. The
frame-size fix direction above still applies; a bigger stack only buys margin.

Update 2026-12-12 (2bb85506f, ColdField): rarely set members of NamedVariable / TypeAndValue / TypedValue moved behind one
pointer, so every temporary shrank (NamedVariable 3192 -> 1336 B). MSVC frames: ParsePostfixExpressionInner 1,334,904 ->
554,760 B, ParseAssignmentExpression 288,744 -> 145,928, CreateOverloadedFunctionCall 200,648 -> 140,840, EmitReturnExpression
189,352 -> 75,528, ParseDeclaration 183,296 -> 93,088; functions over 4 KB 372 -> 183; top 100 together 5.40 -> 2.59 MB.
A nested pointer ternary on Windows now compiles 195 deep (was ~131) and a unary chain 370 deep, where the pre-scan's 400-unit
limit takes over. Remaining: split ParsePostfixExpressionInner's cold branches to get within ~2x of Mac.
