/*
 [The "BSD licence"]
 Copyright (c) 2013 Sam Harwell
 All rights reserved.

 Redistribution and use in source and binary forms, with or without
 modification, are permitted provided that the following conditions
 are met:
 1. Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
 2. Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.
 3. The name of the author may not be used to endorse or promote products
    derived from this software without specific prior written permission.

 THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/** C 2011 grammar built from the C11 Spec */

// $antlr-format alignTrailingComments true, columnLimit 150, minEmptyLines 1, maxEmptyLinesToKeep 1, reflowComments false, useTab false
// $antlr-format allowShortRulesOnASingleLine false, allowShortBlocksOnASingleLine true, alignSemicolons hanging, alignColons hanging

grammar CFlat;

options { contextSuperClass = CFlatRuleContext; superClass = CFlatParserBase; }

// Never produced by the lexer: the post-parse normalizer (LLVMBackend.cpp) retypes a `<` that
// opened a misparsed generic argument list to this, so a re-parse can only read it as relational.
tokens { RelationalLess }

@parser::header {
#include "CFlatParserBase.h"
#include "CFlatRuleContext.h"
}

@lexer::members {
    size_t RawStringOpeningHashCount() {
        const ssize_t firstHashOffset = static_cast<ssize_t>(tokenStartCharIndex + 1)
            - static_cast<ssize_t>(getCharIndex());
        size_t count = 0;
        ssize_t offset = firstHashOffset;
        while (_input->LA(offset) == '#') {
            ++count;
            ++offset;
        }
        return count;
    }

    bool RawStringClosingDelimiterAhead() {
        if (_input->LA(1) != '"')
            return false;
        const size_t hashCount = RawStringOpeningHashCount();
        for (size_t i = 0; i < hashCount; ++i)
            if (_input->LA(static_cast<ssize_t>(i + 2)) != '#')
                return false;
        return true;
    }

    size_t RawStringClosingHashCount() {
        size_t count = 0;
        while (_input->LA(-static_cast<ssize_t>(count + 1)) == '#') ++count;
        return count;
    }

    void ReportUnterminatedRawStringLiteral() {
        getErrorListenerDispatch().syntaxError(this, nullptr, tokenStartLine,
            tokenStartCharPositionInLine, "unterminated raw string literal", std::exception_ptr{});
    }
}

primaryExpression
    : Constant
    | NullPtrConstant
    | Default                                    // 'default' as a VALUE: type comes from the destination
    | Identifier DoubleColon genericIdentifier   // global:: scope-escape qualifier ('global' is a contextual soft keyword, checked in the listener)
    | simdTypeSpecifier                          // static methods on the simd type: simd<T,N>.load(...) / .store(...)
    | operatorCallName
    | String '(' argumentExpressionList ')'      // borrowed builtin string construction
    | genericIdentifier
    | StringLiteral+
    | lambdaExpression
    | tupleExpression
    | elementExpression
    | '(' expression ')'
    | NameOf '(' expression ')'
    | TypeOf '(' expression ')'
    | TypeOf '(' typeSpecifier multiWordTypeSuffix? ')'
    | IidOf '(' typeSpecifier multiWordTypeSuffix? ')'
    | WinrtDelegate '(' typeSpecifier multiWordTypeSuffix? ',' assignmentExpression ')'
    | braceConstruction                          // T{...}: a temporary built like `T tmp{...}`; last, so older alternatives win
    ;

// `T{...}` as a value (ruling 2026-12-05). No statement form has a type directly followed by `{` in
// expression position, so this adds parses without changing any existing one.
braceConstruction
    : braceConstructionType '{' (initializerList ','?)? '}'
    ;

braceConstructionType
    : qualifiedGenericIdentifier
    | Identifier genericTypeParameters
    | memberTypeSpecifier
    | rootQualifiedTypeName
    ;

tupleExpression
    : '(' tupleConstructEntry (',' tupleConstructEntry)+ ')'
    ;

// JSX-like element sugar (see doc/UI.md). Lowers 1:1 to construction + children
// add - LIBRARY-AGNOSTIC: <Tag/> constructs a type named Tag in scope, with no
// compiler dependency on any UI library. Attributes set fields; children are
// nested elements or {expr} interpolations added via the tag's add() method.
elementExpression
    : '<' Identifier elementAttribute* '/' '>'
    | '<' Identifier elementAttribute* '>' elementContent* '<' '/' Identifier '>'
    ;

elementAttribute
    : Identifier '=' StringLiteral
    | Identifier '=' '{' assignmentExpression '}'
    ;

elementContent
    : elementExpression
    | '{' assignmentExpression '}'
    ;

tupleConstructEntry
    : assignmentExpression
    ;

genericAssocList
    : genericAssociation (',' genericAssociation)*
    ;

genericAssociation
    : (typeName | 'default') ':' assignmentExpression
    ;

postfixExpression
    : primaryExpression (
        '[' expression ']'
        | '(' argumentExpressionList ')'
        | ('.' | '->' | QuestionDot) memberNameToken genericTypeParameters?
        | '.' Tilde '(' ')'
        | '++'
        | '--'
    )*
    ;

argumentExpressionList
    : (argumentNamedExpression (',' argumentNamedExpression)*)?
    ;

argumentNamedExpression
    : (Identifier ':')? assignmentExpression
    | Identifier ':' '{' (initializerList ','?)? '}'
    | '{' (initializerList ','?)? '}'
    | '...'
    ;

unaryExpression
    : '__builtin_offsetof' '(' typeName ',' offsetofFieldPath ')'
    | 'sizeof' '(' typeName ')'
    | ('sizeof')+ (
        postfixExpression
        | unaryOperator castExpression
        | 'alignof' '(' typeName ')'
        | newExpression
        | deleteExpression
        | moveExpression
        | operatorStringExpression
    )
    | postfixExpression
    | unaryOperator castExpression
    | 'alignof' '(' typeName ')'
    | 'alignof' '(' unaryExpression ')'
    | newExpression
    | deleteExpression
    | moveExpression
    | operatorStringExpression
    ;

offsetofFieldPath
    : Identifier ('.' Identifier)*
    ;

operatorStringExpression
    : Operator String '(' argumentExpressionList ')'
    ;

unaryOperator
    : '&'
    | '*'
    | '+'
    | '-'
    | '~'
    | '!'
    ;

castExpression
    : '(' castTypeName ')' castExpression
    | unaryExpression
    | DigitSequence // for
    ;

multiplicativeExpression
    : castExpression (('*' | '/' | '%') castExpression)*
    ;

additiveExpression
    : multiplicativeExpression (('+' | '-') multiplicativeExpression)*
    ;

shiftExpression
    : additiveExpression (('<<' | ('>' '>')) additiveExpression)*
    ;

relationalExpression
    : spaceshipExpression (('<' | RelationalLess | '>' | '<=' | '>=') spaceshipExpression)?
    ;

spaceshipExpression
    : shiftExpression (Spaceship shiftExpression)?
    ;

typeCheckExpression
    : relationalExpression (
        Is typeSpecifier multiWordTypeSuffix?
        | As typeSpecifier multiWordTypeSuffix?
    )*
    ;

equalityExpression
    : typeCheckExpression (('==' | '!=') typeCheckExpression)?
    ;

andExpression
    : equalityExpression ('&' equalityExpression)*
    ;

exclusiveOrExpression
    : andExpression ('^' andExpression)*
    ;

inclusiveOrExpression
    : exclusiveOrExpression ('|' exclusiveOrExpression)*
    ;

logicalAndExpression
    : inclusiveOrExpression ('&&' inclusiveOrExpression)*
    ;

logicalOrExpression
    : logicalAndExpression ('||' logicalAndExpression)*
    ;

conditionalExpression
    : logicalOrExpression (
        '?' expression ':' conditionalExpression
        | QuestionQuestion conditionalExpression
    )?
    ;

assignmentExpression
    : unaryExpression assignmentOperator assignmentExpression
    | castAssignmentTarget assignmentExpression
    | conditionalExpression
    | DigitSequence // for
    ;

castAssignmentTarget
    : '(' castAssignmentTypeName ')' castExpression '='
    ;

castAssignmentTypeName
    : Identifier ('.' memberNameToken)*
    ;

structOrUnionSpecifier
    : structClassUnion genericIdentifier '{' structDeclarationList '}'
    | structClassUnion genericIdentifier
    ;

assignmentOperator
    : '='
    | '*='
    | '/='
    | '%='
    | '+='
    | '-='
    | '<<='
    | '>>='
    | '&='
    | '^='
    | '|='
    | '??='
    ;

expression
    : assignmentExpression
    //    : assignmentExpression (',' assignmentExpression)*
    ;

constantExpression
    : conditionalExpression
    ;

declaration
    : annotationList? declarationSpecifiers initDeclaratorList ';'
    | annotationList? enumSpecifier ';'
    ;

// Identifier is accepted so an annotation can name a type/interface directly
// (e.g. [Capability(ILockable, ICvWaitable)]), which keeps LSP go-to-definition working.
annotationArg
    : StringLiteral
    | Constant
    | Identifier
    ;

annotationArgList
    : annotationArg (',' annotationArg)*
    ;

annotation
    : '[' Identifier ('(' annotationArgList ')')? ']'
    ;

annotationList
    : annotation+
    ;

declarationSpecifiers
    : declarationSpecifier+
    ;

declarationSpecifier
    : storageClassSpecifier
    | typeSpecifier '?'? pointer? arrayTypeSuffix?
    | typeQualifier
    | functionSpecifier
    | alignmentSpecifier
    ;

arrayDimSpec
    : ('[' assignmentExpression? ']')+   // empty brackets `T[]` = thin noalias array-view; sized `T[N]` = fixed array
    ;

// `[]`/`[N]` brackets optionally followed by a trailing '*'. Shared by declarationSpecifier
// and abstractDeclarator (cast/sizeof) so the two paths cannot drift. The trailing '*'
// (pointer-to-array-view `T[]*` / pointer-to-fixed-array `T[N]*`) is never a valid type;
// it is admitted here only so the listener can emit a targeted diagnostic instead of an
// ANTLR "no viable alternative" dump.
arrayTypeSuffix
    : arrayDimSpec arrayPtrSuffix?
    ;

arrayPtrSuffix
    : '*'+   // trailing '*' after '[]'/'[N]'; never a valid type - caught for a diagnostic
    ;

initDeclaratorList
    : initDeclarator (',' initDeclarator)*
    ;

initDeclarator
    : declarator ':' constantExpression ('=' initializer)?   // bitfield: int flags : 3 = 0;  (width 0 closes the unit)
    | declarator ('=' initializer)?
    | declarator '{' (initializerList ','?)? '}'
    ;

storageClassSpecifier
    : 'typedef'
    | 'extern'
    | 'static'
    | ThreadLocal
    | 'register'
    ;

typeSpecifier
    : 'void'
    | 'char'
    | 'short'
    | 'int'
    | 'long'
    | 'float'
    | 'double'
    | 'signed'
    | 'unsigned'
    | Bool
    | 'string'
    | 'i8'
    | 'i16'
    | 'i32'
    | 'i64'
    | 'i128'
    | 'u8'
    | 'u16'
    | 'u32'
    | 'u64'
    | 'u128'
    | 'va_list'
    | structClassUnion
    | 'auto'
    | Move                           // soft keyword - ownership modifier on parameters
    | rootQualifiedTypeName          // global:: scope escape in a type position
    | memberTypeSpecifier            // member type of a generic instantiation (e.g. std.vector<int>.value_type)
    | qualifiedGenericIdentifier     // namespace-qualified type (e.g. MathAdv.MyNumber, Windows.Foundation.IReference<int>)
    | genericIdentifier
    | functionPointerSpecifier
    | simdTypeSpecifier
    | tupleTypeSpecifier
    | 'const' '(' typeName ')'   // const(T): whole-word const on an inner type
    | '(' 'const' typeName ')'   // (const T): same meaning
    ;

// Builtin special-form vector type: simd<T,N>. 'simd' is an inline-literal soft keyword
// (same mechanism as 'function'). N is parsed as an expression and constant-folded in the
// listener (mirrors arrayDimSpec); it must fold to a power-of-2 integer in [2,64].
simdTypeSpecifier
    : 'simd' '<' typeSpecifier multiWordTypeSuffix? ',' assignmentExpression '>'
    ;

tupleTypeSpecifier
    : '(' tupleTypeEntry (',' tupleTypeEntry)+ ')'
    | '(' tupleTypePackEntry ')'
    ;

tupleTypePackEntry
    : typeSpecifier multiWordTypeSuffix? Ellipsis
    ;

tupleTypeEntry
    : Identifier? typeSpecifier multiWordTypeSuffix? pointer? arrayTypeSuffix?   // leading `unique` qualifies an owning tuple element; `T[]` is a noalias array-view member
    ;

// `function<...>` is the thin C function pointer; `Lambda<...>` is the fat owning
// closure (library type). Both share this rule; the listener distinguishes them
// by which keyword token is present.
functionPointerSpecifier
    : Function '<' functionReturnQualifier? typeSpecifier multiWordTypeSuffix? pointer? '(' functionPointerParamList? ')' '>'
    | Function
    | Lambda '<' functionReturnQualifier? typeSpecifier multiWordTypeSuffix? pointer? '(' functionPointerParamList? ')' '>'
    | Lambda
    ;

// `alias` remains a soft keyword: the listener validates the Identifier text in this
// qualifier rule instead of reserving it in the lexer.
functionReturnQualifier
    : Move
    | Identifier
    ;

functionPointerParamList
    : functionPointerParam (',' functionPointerParam)*
    ;

functionPointerParam
    : Move? typeSpecifier multiWordTypeSuffix? pointer? arrayTypeSuffix?
    ;

lambdaExpression
    : '(' lambdaParamList? ')' trailingConst? FatArrow lambdaBody
    ;

lambdaParamList
    : lambdaParam (',' lambdaParam)*
    ;

lambdaParam
    : Move? typeSpecifier multiWordTypeSuffix? pointer? Identifier   // leading Move = the parameter is an ownership sink, matching `Lambda<void(move T)>`
    ;

lambdaBody
    : compoundStatement
    | assignmentExpression
    ;

genericTypeParameters
    : '<' typeParameterList '>'
    ;

typeParameterList
    : (typeParameterEntry (',' typeParameterEntry)*)?
    ;

typeParameterEntry
    : valueParameterDeclaration
    | functionTypeArgument
    | Identifier? Const? typeSpecifier multiWordTypeSuffix? pointer? arrayTypeSuffix? Ellipsis?   // `Const` is refused (#14); leading Identifier is the `unique` ownership qualifier (soft keyword, validated in the listener); `T[]` arg = a noalias array-view; `[N]`/`[]*` rejected in the listener
    | shiftExpression                                                 // compile-time VALUE argument, e.g. `8`, `CAP*2`, `(A>B)`
    ;
// C and C++ permit several primitive type spellings in one type argument, such as
// unsigned int and unsigned long long. The listener canonicalizes these spellings.
multiWordTypeSuffix
    : multiWordPrimitiveSpecifier+
    ;

// Only primitive words may continue a multi-word primitive spelling. Keeping user-defined
// identifiers out of this rule is load-bearing: after `new Type(`, the identifiers in the
// constructor argument list must not be mistaken for a type suffix.
multiWordPrimitiveSpecifier
    : 'void' | 'char' | 'short' | 'int' | 'long' | 'float' | 'double'
    | 'signed' | 'unsigned' | Bool | 'string'
    | 'i8' | 'i16' | 'i32' | 'i64' | 'i128'
    | 'u8' | 'u16' | 'u32' | 'u64' | 'u128'
    | 'va_list'
    ;
// Bare C/C++ function type, used as a class-template argument (`std.function<int(int)>`).
functionTypeArgument
    : typeSpecifier multiWordTypeSuffix? pointer? '(' functionPointerParamList? ')'
    ;

// A compile-time VALUE generic parameter: `struct Buf<T, int N>`. The primitive type token
// decides the branch on the FIRST token, so it can never collide with the `unique`/`alias`
// leading Identifier of a type argument. No `const` marker - const is implied by the position.
// A trailing value parameter may carry a DEFAULT: `struct unique<T, int ALIGN = 0>`. The
// default is a constant expression at shift level, the same level a use-site value argument
// uses, so a '>' can never be mistaken for an operator inside it.
valueParameterDeclaration
    : valueParameterType Identifier ('=' shiftExpression)?
    | nonIntegralValueParameterType Identifier ('=' shiftExpression)?
    ;

valueParameterType
    : 'char' | 'short' | 'int' | 'long' | Bool
    | 'i8' | 'i16' | 'i32' | 'i64' | 'i128' | 'u8' | 'u16' | 'u32' | 'u64' | 'u128'
    ;

// Recognized only to be REJECTED in the listener with a message naming the allowed set - the
// same parse-then-diagnose shape the C-style array declarator uses. Dropping this alternative
// would report `float N` as an unparseable token soup instead.
nonIntegralValueParameterType
    : 'float' | 'double' | 'string' | 'void'
    ;

whereClause
    : Where typeParameterConstraint (',' typeParameterConstraint)*
    ;

typeParameterConstraint
    : Identifier ':' genericIdentifier
    | assignmentExpression
    ;

structClassUnion
    : 'struct'
    | 'union'
    | Class
    ;

structDeclarationList
    : structDeclaration+
    ;

structDeclaration // The first two rules have priority order and cannot be simplified to one expression.
    : specifierQualifierList structDeclaratorList ';'
    | specifierQualifierList ';'
    ;

specifierQualifierList
    : typeQualifier? (typeSpecifier)*
    ;

structDeclaratorList
    : structDeclarator (',' structDeclarator)*
    ;

structDeclarator
    : initDeclarator
    | declarator? ':' constantExpression ('=' initializer)?
    ;

enumSpecifier
    : 'enum' Identifier ':' typeSpecifier multiWordTypeSuffix? '{' enumeratorList ','? '}'
    ;

enumeratorList
    : enumerator (',' enumerator)*
    ;

enumerator
    : enumerationConstant ('=' constantExpression)?
    ;

enumerationConstant
    : Identifier
    ;

typeQualifier
    : 'const'
    ;

functionSpecifier
    : 'inline'
    | 'stdcall'
    | 'cdecl'
    | 'declspec' '(' Identifier ')'
    ;

// Unified alignment specifier (PREFIX / attribute position). arg1 = SLOT / type alignment
// (0 = natural slot). Optional arg2 = ALLOCATION alignment of the heap BLOCK a pointer /
// array-view owns, so a field / move param / return type and the matching `new T[n]` agree
// and the free site routes to __delete_aligned. arg2 is positional for now; a named form
// (`alignas(alloc: 64)`) can be added later without touching the parse machinery.
alignmentSpecifier
    : 'alignas' '(' (typeName | constantExpression) (',' constantExpression)? ')'
    ;

declarator
    : directDeclarator
    | directDeclarator '(' parameterTypeList ')' trailingConst? // function declaration
    | directDeclarator '(' identifierList? ')' trailingConst?
    ;

// `int get() const`: a const member function (its `this` is `const S*`). Only a member function
// may carry it; the listener refuses it elsewhere.
trailingConst
    : Const
    ;

directDeclarator
    : (Identifier | Move)
    | (Identifier | Move) ':' DigitSequence  // bit field
    | (Identifier | Move) '[' assignmentExpression ']'  // C-style fixed-size array
    | '(' declarator ')'
    ;

pointer
    : ('*' typeQualifierList?)+ // ^ - Blocks language extension
    ;

typeQualifierList
    : typeQualifier+
    ;

parameterTypeList
    : parameterList (',' '...')?
    ;

parameterList
    : parameterDeclaration (',' parameterDeclaration)*
    ;

parameterDeclaration
    : lockClause? declarationSpecifiers declarator ('=' initializer)?
    | lockClause? declarationSpecifiers abstractDeclarator?
    ;

identifierList
    : Identifier (',' Identifier)*
    ;

typeName
    : specifierQualifierList abstractDeclarator?
    ;

// A top-level const needs a declarator, so `(const T)` never opens a cast and `(const T)*`
// always starts a type.
castTypeName
    : typeSpecifier+ abstractDeclarator?
    | typeQualifier typeSpecifier* abstractDeclarator
    ;

abstractDeclarator
    : pointer
    | pointer? arrayTypeSuffix   // `(T[])` cast target = the noalias array-view escape (explicit T* -> T[]); trailing '*' caught for a diagnostic
    ;

typedefName
    : Identifier
    ;

initializer
    // `Default` FIRST: `default` is also a primaryExpression now, and both alternatives match the
    // bare token - ANTLR breaks that tie by alternative order, so the initializer form must win.
    : Default
    | assignmentExpression
    | '{' (initializerList ','?)? '}'
    ;

initializerList
    : fieldInit (',' fieldInit)*
    ;

fieldInit
    : '.'? Identifier '=' assignmentExpression          // named struct field:    {.x = 1}
    | '.'? Identifier '=' '{' (initializerList ','?)? '}'  // named nested/list brace field
    | assignmentExpression ':' assignmentExpression      // dictionary key:value:   {k: v}
    | assignmentExpression                               // positional list/array:  {v0, v1}
    | '{' (initializerList ','?)? '}'                   // nested fixed-array row
    ;

statement
    : labeledStatement
    | compoundStatement
    | expectErrorStatement
    | expressionStatement
    | selectionStatement
    | iterationStatement
    | vectorizeStatement
    | jumpStatement
    | lockStatement
    | ('volatile') '(' (
        logicalOrExpression (',' logicalOrExpression)*
    )? (':' (logicalOrExpression (',' logicalOrExpression)*)?)* ')' ';'
    ;

// 'vectorize' is a prefix modifier on a counted loop. It reuses iterationStatement
// so 'vectorize for (...)' and 'vectorize while (...)' both parse; codegen rejects
// the loop forms that cannot be vectorized (do-while, foreach). 'vectorize' is a
// soft keyword (inline literal, same mechanism as 'lock'/'program').
vectorizeStatement
    : 'vectorize' ('(' Identifier ')')? iterationStatement
    ;

lockStatement
    : lockClause compoundStatement
    ;

lockClause
    : 'lock' '(' lockArgList ')'
    ;

lockArgList
    : expression (',' expression)*
    ;

labeledStatement
    : Identifier ':' statement?
    | 'case' constantExpression ':' statement                          // C-style value case
    | 'default' ':' statement                                          // C-style default
    | 'case' typeSpecifier multiWordTypeSuffix? pointer Identifier? FatArrow statement      // arm-style type pointer case (e.g. case Quit* q =>)
    | 'case' constantExpression FatArrow statement                     // arm-style value/type case
    | 'default' FatArrow statement                                     // arm-style wildcard
    ;

compoundStatement
    : '{' blockItemList? '}'
    ;

blockItemList
    : blockItem+
    ;

blockItem
    : statement
    | declaration
    | usingDeclaration
    | destructuringDeclaration
    ;

destructuringDeclaration
    : Auto? '(' destructuringEntry (',' destructuringEntry)+ ')' '=' assignmentExpression ';'
    ;

destructuringEntry
    : declarationSpecifiers Identifier
    | Identifier
    ;

expressionStatement
    : expression? ';'
    ;

selectionStatement
    : 'if' 'const'? '(' expression ')' statement ('else' statement)?
    | 'switch' '(' expression ')' statement
    ;

iterationStatement
    : While '(' expression ')' statement
    | Do statement While '(' expression ')' ';'
    | For '(' forCondition ')' statement
    | For '(' declarationSpecifiers Identifier In expression ')' statement
    ;

//    |   'for' '(' expression? ';' expression?  ';' forUpdate? ')' statement
//    |   For '(' declaration  expression? ';' expression? ')' statement

forCondition
    : (expressionStatement | forDeclaration) assignmentExpression? ';' forExpression?
    ;

forDeclaration
    : declarationSpecifiers initDeclaratorList? ';'
    ;

forExpression
    : assignmentExpression (',' assignmentExpression)*
    ;

jumpStatement
    : (
        'continue'
        | 'break'
        | 'return' Default
        | 'return' returnBraceInitializer
        | 'return' expression?
        | 'return' compoundStatement
    ) ';'
    ;

returnBraceInitializer
    : '{' initializerList ','? '}'
    ;

expectErrorStatement
    : 'expect_error' '(' StringLiteral ')' (compoundStatement | ';')
    ;

expectErrorDeclaration
    : 'expect_error' '(' StringLiteral ')' ('{' externalDeclaration+ '}' | ';')
    ;

compilationUnit
    : translationUnit? EOF
    ;

translationUnit
    : externalDeclaration+
    ;

externalDeclaration
    : annotationDefinition
    | classDefinition
    | structDefinition
    | programDefinition
    | functionDefinition
    | interfaceDefinition
    | declaration
    | namespaceDefinition
    | usingDeclaration
    | importDeclaration
    | ifConstDeclaration
    | expectErrorDeclaration
    | lockFieldGroup
    | ';' // stray ;
    ;

annotationDefinition
    : Annotation Identifier '{' declaration* '}' ';'
    ;

ifConstDeclaration
    : 'if' 'const' '(' expression ')' '{' ifConstBlock '}' ('else' ('{' ifConstBlock '}' | ifConstDeclaration))?
    ;

ifConstBlock
    : externalDeclaration*
    ;

usingDeclaration
    : Using (Identifier | String) '=' Const? typeSpecifier multiWordTypeSuffix? pointer? arrayTypeSuffix? ';'   // `const W`: whole-word const, as in a declaration
    ;

importDeclaration
    : Import importGroup (As Identifier)? libClause? frameworkClause? defineClause* fromClause? ';'
    | Import Identifier StringLiteral As Identifier ';'
    | Import 'package-vcpkg' StringLiteral fromClause defineClause* ';'
    | Import 'package-nuget' importGroup fromClause priClause? defineClause* ';'
    | Import Identifier importGroup libClause? frameworkClause? defineClause* ';'
    ;

// A plain file import target: either a single bare filename or a brace-wrapped comma
// list of them. The list form is a shorthand for writing several `import "file";` lines
// (so `import { "sqlite3.h", "sqlite3.c" };` binds the header and compiles the .c). Each
// entry routes exactly like a plain `import "x";`; `as` applies only to a single filename.
// Keyword-prefixed forms use this rule for their filenames, except package-vcpkg and the
// `as`-qualified form, whose dedicated alternatives retain a direct StringLiteral.
importGroup
    : StringLiteral
    | '{' StringLiteral (',' StringLiteral)* ','? '}'
    ;

// Optional inline import library (or libraries) for a header binding:
//   import "windows.h" lib "user32.lib";
//   import "windows.h" lib { "user32.lib", "gdi32.lib" };   // brace list for several
// The brace-list form mirrors the `import { "a", "b" }` group spelling and exists because
// one header (e.g. <windows.h>) commonly fans out to several system import libs. A bare
// library name that is not found beside the importing .cb is resolved against the system
// lib search paths (the Windows SDK dir cflat already discovered for the header). Kept as
// a sub-rule so importDeclaration still has a single direct StringLiteral.
libClause
    : Identifier StringLiteral
    | Identifier '{' StringLiteral (',' StringLiteral)* ','? '}'
    ;

// Optional inline macOS framework(s) to link for a header binding (S3):
//   import package "CoreGraphics/CoreGraphics.h" framework "CoreGraphics";
//   import "x.h" framework { "CoreFoundation", "CoreGraphics" };
// Mirrors libClause: the names route through the same AddFrameworkImport accumulator
// (-> -framework at link). Standalone `import framework "X";` stays a separate form.
frameworkClause
    : Identifier StringLiteral
    | Identifier '{' StringLiteral (',' StringLiteral)* ','? '}'
    ;

// Optional inline preprocessor define(s) for a header binding, scoped to THIS
// import's clang AST dump and appended on top of the process-wide --c-define:
//   import package "x.h" lib "y.lib" define "FOO" define "BAR=2";
//   import package-vcpkg "SDL3/SDL.h" from "sdl3" define "SDL_MAIN_HANDLED";
// Sub-rule (like libClause) so importDeclaration keeps a single direct StringLiteral.
defineClause
    : Identifier StringLiteral
    ;

// Optional inline pri deployment for a package-nuget import (WinUI/MRT):
//   import package-nuget "Microsoft.UI.Xaml.winmd" from "Id/1.2.3" pri "Foo.pri";
// The named .pri is located inside the resolved package and copied next to the
// output exe as <exe>.pri. Only valid on the package-nuget import alternative.
priClause
    : Identifier StringLiteral
    ;

// Required source spec on an `import package-vcpkg` / `import package-nuget` line:
//   import package-vcpkg "curl/curl.h" from "curl";        // vcpkg port (optional [features])
//   import package-vcpkg "curl/curl.h" from "curl[ssl]";
//   import package-nuget "WebView2.h" from "Microsoft.Web.WebView2/1.0.3179.45";  // nuget id[/version]
// Sub-rule so importDeclaration keeps a single direct StringLiteral.
fromClause
    : Identifier StringLiteral
    ;

namespaceDefinition
    : Namespace Identifier ('.' Identifier)* '{' (externalDeclaration)* '}'
    ;

functionDefinition
    : declarationSpecifiers? (directDeclarator | operatorFunctionId) genericTypeParameters? '(' parameterTypeList? ')' trailingConst? constructorInitializerList? whereClause? lockClause? (compoundStatement | '=' Default ';')
    ;

// A C++ member initializer list; the listener refuses it anywhere but on a constructor body.
constructorInitializerList
    : ':' constructorInitializer (',' constructorInitializer)*
    ;

// A field or (in a [cpp] struct) a base. `argumentExpressionList` itself matches `()`.
constructorInitializer
    : baseSpecifier '(' argumentExpressionList ')'
    ;

structDefinition
    : annotationList? 'struct' alignmentSpecifier? directDeclarator genericTypeParameters? whereClause? (':' baseSpecifier (',' baseSpecifier)*)? '{' aggregateMember* '}' ';'
    | annotationList? 'union' alignmentSpecifier? directDeclarator genericTypeParameters? whereClause? '{' aggregateMember* '}' ';'
    ;

classDefinition
    : annotationList? Class alignmentSpecifier? directDeclarator genericTypeParameters? whereClause? (':' baseSpecifier (',' baseSpecifier)*)? '{' aggregateMember* '}' ';'
    ;

// A base-clause entry: the name of an implemented interface, optionally namespace-qualified
// (`shapes.IS`) and optionally generic (`IBox<int>`). A base clause is always a type position,
// so the dotted form is a namespace path - never member access - which is why this is its own
// rule rather than genericIdentifier (used in expression positions too).
baseSpecifier
    : Identifier ('.' Identifier)* genericTypeParameters?
    ;

// A struct/class body member. Extracted into a named rule (rather than an inline
// `(declaration | functionDefinition | ...)*` closure) so ANTLR's adaptive prediction
// gets the same full-context decision it uses for `externalDeclaration+` at file scope.
// The inline closure could not disambiguate a field whose type carries an empty-bracket
// arrayDimSpec (the `int[]` array-view) from a `functionDefinition`, since both begin
// with `declarationSpecifiers`; the named rule resolves it.
aggregateMember
    : declaration
    | usingDeclaration
    | functionDefinition
    | destructorDefinition
    | structDefinition
    | classDefinition
    | anonymousAggregateMember
    | nestedAggregateField
    | lockFieldGroup
    | ifConstMember
    ;

// C11 anonymous aggregates have no tag. The optional declarator makes a named field of an
// anonymous aggregate type; without it the member is transparent in the enclosing record.
anonymousAggregateMember
    : ('struct' | 'union') alignmentSpecifier? '{' aggregateMember* '}' directDeclarator? ('=' initializer)? ';'
    ;

// A tagged inline aggregate can also declare its field (`union U { ... } value;`). Keep this
// separate from structDefinition, whose one directDeclarator is the nested type name.
nestedAggregateField
    : ('struct' | 'union') alignmentSpecifier? directDeclarator '{' aggregateMember* '}' directDeclarator ('=' initializer)? ';'
    ;

// Member-scope `if const`. Mirrors the file-scope ifConstDeclaration/ifConstBlock pair so the
// then/else arms are indexable via ifConstMemberBlock().
ifConstMember
    : 'if' 'const' '(' expression ')' '{' ifConstMemberBlock '}' ('else' ('{' ifConstMemberBlock '}' | ifConstMember))?
    ;

ifConstMemberBlock
    : aggregateMember*
    ;

lockFieldGroup
    : lockClause '{' (declaration | functionDefinition)+ '}'
    ;

programDefinition
    : Identifier directDeclarator (':' Identifier (',' Identifier)*)? '{' (declaration | functionDefinition | destructorDefinition)* '}' ';'
    ;

genericIdentifier
    : Identifier genericTypeParameters?
    ;

// A namespace-qualified type name, optionally generic. Type positions only (never an expression -
// `a.b` there is member access), which is why this is separate from genericIdentifier. WinMD types
// are always spelled this way (e.g. Windows.Foundation.Collections.IVector<Microsoft.UI.Xaml.UIElement>).
// `String` is a trailing component so `std.string` can be named (no CFlat member can be spelled
// `string` - it is a lexer keyword); at statement scope `a.string b;` reads as a declaration, like `a.b`.
qualifiedGenericIdentifier
    : Identifier ('.' memberNameToken)+ genericTypeParameters?
    ;

// Root-only type spelling. `global` remains a contextual Identifier and is validated by the
// listener, matching the expression form; this rule adds no lexer token or parser predicate.
rootQualifiedTypeName
    : Identifier DoubleColon Identifier ('.' memberNameToken)*
    ;

// A member type of a generic instantiation; member segments can also be nested templates.
// Kept ahead of qualifiedGenericIdentifier so nested member templates stay in this type-only rule.
// Expression parsing remains separate, where `a<b>.c` is member access.
memberTypeSpecifier
    : memberTypeOwner ('.' memberTypeMember)+
    ;

memberTypeOwner
    : Identifier ('.' memberNameToken)* genericTypeParameters
    ;

memberTypeMember
    : memberNameToken genericTypeParameters?
    ;

memberNameToken
    : Identifier
    | Auto
    | Break
    | Case
    | Char
    | Const
    | Continue
    | Default
    | Do
    | Double
    | Else
    | Enum
    | Extern
    | Float
    | For
    | Function
    | Lambda
    | Goto
    | If
    | Inline
    | Int
    | Long
    | Register
    | Restrict
    | Return
    | Short
    | Signed
    | Sizeof
    | Static
    | Struct
    | Class
    | NameOf
    | TypeOf
    | IidOf
    | WinrtDelegate
    | Is
    | As
    | Interface
    | Where
    | Namespace
    | Using
    | Import
    | Annotation
    | In
    | Switch
    | Typedef
    | Union
    | Unsigned
    | Void
    | Volatile
    | While
    | Bool
    | Complex
    | Generic
    | Imaginary
    | Noreturn
    | ThreadLocal
    | New
    | Delete
    | Move
    | Operator
    | String
    | 'lock'
    | 'vectorize'
    | 'expect_error'
    | 'asm'
    | 'stdcall'
    | 'cdecl'
    | 'i8'
    | 'i16'
    | 'i32'
    | 'i64'
    | 'i128'
    | 'u8'
    | 'u16'
    | 'u32'
    | 'u64'
    | 'u128'
    | 'va_list'
    | 'simd'
    ;

destructorDefinition
    : Tilde Identifier '(' ')' (compoundStatement | '=' Default ';')
    ;

newExpression
    : New typeQualifier? typeSpecifier multiWordTypeSuffix? pointer? ('(' argumentExpressionList ')')?
    | New typeQualifier? typeSpecifier multiWordTypeSuffix? pointer? '[' assignmentExpression ']' alignmentSpecifier?
    | New typeQualifier? typeSpecifier multiWordTypeSuffix? '{' (initializerList ','?)? '}'
    ;

moveExpression
    : Move unaryExpression
    ;

deleteExpression
    : Delete '[' deleteArraySize ']' expression
    | Delete '[' ']' expression
    | Delete expression
    ;

deleteArraySize
    : expression
    ;

operatorFunctionId
    : Operator (New | Delete | String | Bool
               | Plus | Minus | Star | Div | Mod | And | Or | Caret
               | PlusPlus | MinusMinus
               | PlusAssign | MinusAssign | StarAssign | DivAssign | ModAssign
               | LeftShiftAssign | RightShiftAssign | AndAssign | XorAssign | OrAssign
               | Assign | Equal | NotEqual | Less | LessEqual | Greater | GreaterEqual
               | Spaceship
               | LeftShift | Greater Greater
               | LeftBracket RightBracket
               | LeftParen RightParen
               | Arrow
               | Not | Tilde
               | typeName)
    ;

operatorCallName
    : Operator (New | Delete) (LeftBracket RightBracket)?
    ;

interfaceDefinition
    : annotationList? Interface genericIdentifier (':' baseSpecifier (',' baseSpecifier)*)? '{' interfaceMember* '}' ';'
    ;

// An interface body member. Extracted into a named rule for the same reason aggregateMember was
// (see above): it gives the if-const alternative a single place to hang off, and lets both passes
// route every member walk through one resolution step.
interfaceMember
    : interfaceMethod
    | interfaceField
    | ifConstInterfaceMember
    ;

// Interface-scope `if const`. Mirrors ifConstMember so the then/else arms are indexable via
// ifConstInterfaceBlock().
ifConstInterfaceMember
    : 'if' 'const' '(' expression ')' '{' ifConstInterfaceBlock '}' ('else' ('{' ifConstInterfaceBlock '}' | ifConstInterfaceMember))?
    ;

ifConstInterfaceBlock
    : interfaceMember*
    ;

interfaceMethod
    : declarationSpecifiers (directDeclarator | operatorFunctionId) '(' parameterTypeList? ')' trailingConst? ';'
    ;

interfaceField
    : declarationSpecifiers directDeclarator ';'
    ;

Auto
    : 'auto'
    ;

Break
    : 'break'
    ;

Case
    : 'case'
    ;

Char
    : 'char'
    ;

Const
    : 'const'
    ;

Continue
    : 'continue'
    ;

Default
    : 'default'
    ;

Do
    : 'do'
    ;

Double
    : 'double'
    ;

Else
    : 'else'
    ;

Enum
    : 'enum'
    ;

Extern
    : 'extern'
    ;

Float
    : 'float'
    ;

For
    : 'for'
    ;

Function
    : 'function'
    ;

Lambda
    : 'Lambda'
    ;

Goto
    : 'goto'
    ;

If
    : 'if'
    ;

Inline
    : 'inline'
    ;

Int
    : 'int'
    ;

Long
    : 'long'
    ;

Register
    : 'register'
    ;

Restrict
    : 'restrict'
    ;

Return
    : 'return'
    ;

Short
    : 'short'
    ;

Signed
    : 'signed'
    ;

Sizeof
    : 'sizeof'
    ;

Static
    : 'static'
    ;

Struct
    : 'struct'
    ;

Class
    : 'class'
    ;

NameOf
    : 'nameof'
    ;

TypeOf
    : 'typeof'
    ;

IidOf
    : 'iidof'
    ;

WinrtDelegate
    : 'winrtDelegate'
    ;

Is
    : 'is'
    ;

As
    : 'as'
    ;

Interface
    : 'interface'
    ;

Where
    : 'where'
    ;

Namespace
    : 'namespace'
    ;

Using
    : 'using'
    ;

Import
    : 'import'
    ;

Annotation
    : 'annotation'
    ;

In
    : 'in'
    ;

Switch
    : 'switch'
    ;

Typedef
    : 'typedef'
    ;

Union
    : 'union'
    ;

Unsigned
    : 'unsigned'
    ;

Void
    : 'void'
    ;

Volatile
    : 'volatile'
    ;

While
    : 'while'
    ;

Alignas
    : '_Alignas'
    ;

Alignof
    : '_Alignof'
    ;

Atomic
    : '_Atomic'
    ;

Bool
    : 'bool' | '_Bool'
    ;

Complex
    : '_Complex'
    ;

Generic
    : '_Generic'
    ;

Imaginary
    : '_Imaginary'
    ;

Noreturn
    : '_Noreturn'
    ;

ThreadLocal
    : 'thread_local'
    ;

New
    : 'new'
    ;

Delete
    : 'delete'
    ;

Move
    : 'move'
    ;

Operator
    : 'operator'
    ;

String
    : 'string'
    ;

LeftParen
    : '('
    ;

RightParen
    : ')'
    ;

LeftBracket
    : '['
    ;

RightBracket
    : ']'
    ;

LeftBrace
    : '{'
    ;

RightBrace
    : '}'
    ;

Less
    : '<'
    ;

Spaceship
    : '<=>'
    ;

LessEqual
    : '<='
    ;

Greater
    : '>'
    ;

GreaterEqual
    : '>='
    ;

LeftShift
    : '<<'
    ;

Plus
    : '+'
    ;

PlusPlus
    : '++'
    ;

Minus
    : '-'
    ;

MinusMinus
    : '--'
    ;

Star
    : '*'
    ;

Div
    : '/'
    ;

Mod
    : '%'
    ;

And
    : '&'
    ;

Or
    : '|'
    ;

AndAnd
    : '&&'
    ;

OrOr
    : '||'
    ;

Caret
    : '^'
    ;

Not
    : '!'
    ;

Tilde
    : '~'
    ;

QuestionDot
    : '?.'
    ;

QuestionQuestionAssign
    : '??='
    ;

QuestionQuestion
    : '??'
    ;

Question
    : '?'
    ;

DoubleColon
    : '::'
    ;

Colon
    : ':'
    ;

Semi
    : ';'
    ;

Comma
    : ','
    ;

Assign
    : '='
    ;

// '*=' | '/=' | '%=' | '+=' | '-=' | '<<=' | '>>=' | '&=' | '^=' | '|='
StarAssign
    : '*='
    ;

DivAssign
    : '/='
    ;

ModAssign
    : '%='
    ;

PlusAssign
    : '+='
    ;

MinusAssign
    : '-='
    ;

LeftShiftAssign
    : '<<='
    ;

RightShiftAssign
    : '>>='
    ;

AndAssign
    : '&='
    ;

XorAssign
    : '^='
    ;

OrAssign
    : '|='
    ;

Equal
    : '=='
    ;

NotEqual
    : '!='
    ;

Arrow
    : '->'
    ;

FatArrow
    : '=>'
    ;

Dot
    : '.'
    ;

Ellipsis
    : '...'
    ;

// Antlr matches Rules by the order they appear in the grammar.
// Thus, declaring Constant before Identifier.
Constant
    : IntegerConstant
    | BooleanConstant
    | FloatingConstant
    //|   EnumerationConstant
    | CharacterConstant
    ;

NullPtrConstant
    : 'nullptr'
    ;

Identifier
    : IdentifierNondigit (IdentifierNondigit | Digit)*
    ;

fragment IdentifierNondigit
    : Nondigit
    | UniversalCharacterName
    //|   // other implementation-defined characters...
    ;

fragment Nondigit
    : [a-zA-Z_]
    ;

fragment Digit
    : [0-9]
    ;

fragment UniversalCharacterName
    : '\\u' HexQuad
    | '\\U' HexQuad HexQuad
    ;

fragment HexQuad
    : HexadecimalDigit HexadecimalDigit HexadecimalDigit HexadecimalDigit
    ;

fragment IntegerConstant
    : DecimalConstant IntegerSuffix?
    | OctalConstant IntegerSuffix?
    | HexadecimalConstant IntegerSuffix?
    | BinaryConstant IntegerSuffix?
    ;

fragment BinaryConstant
    : '0' [bB] [0-1]+
    ;

fragment DecimalConstant
    : NonzeroDigit Digit*
    ;

fragment OctalConstant
    : '0' OctalDigit*
    ;

fragment HexadecimalConstant
    : HexadecimalPrefix HexadecimalDigit+
    ;

fragment HexadecimalPrefix
    : '0' [xX]
    ;

fragment NonzeroDigit
    : [1-9]
    ;

fragment OctalDigit
    : [0-7]
    ;

fragment HexadecimalDigit
    : [0-9a-fA-F]
    ;

fragment IntegerSuffix
    : UnsignedSuffix LongSuffix?
    | UnsignedSuffix LongLongSuffix
    | LongSuffix UnsignedSuffix?
    | LongLongSuffix UnsignedSuffix?
    ;

fragment UnsignedSuffix
    : [uU]
    ;

fragment LongSuffix
    : [lL]
    ;

fragment LongLongSuffix
    : 'll'
    | 'LL'
    ;

BooleanConstant
    : TRUE
    | FALSE
    ;

TRUE 
    : 'true'
    ;

FALSE 
    : 'false'
    ;

fragment FloatingConstant
    : DecimalFloatingConstant
    | HexadecimalFloatingConstant
    ;

fragment DecimalFloatingConstant
    : FractionalConstant ExponentPart? FloatingSuffix?
    | DigitSequence ExponentPart FloatingSuffix?
    ;

fragment HexadecimalFloatingConstant
    : HexadecimalPrefix (HexadecimalFractionalConstant | HexadecimalDigitSequence) BinaryExponentPart FloatingSuffix?
    ;

fragment FractionalConstant
    : DigitSequence? '.' DigitSequence
    | DigitSequence '.'
    ;

fragment ExponentPart
    : [eE] Sign? DigitSequence
    ;

fragment Sign
    : [+-]
    ;

DigitSequence
    : Digit+
    ;

fragment HexadecimalFractionalConstant
    : HexadecimalDigitSequence? '.' HexadecimalDigitSequence
    | HexadecimalDigitSequence '.'
    ;

fragment BinaryExponentPart
    : [pP] Sign? DigitSequence
    ;

fragment HexadecimalDigitSequence
    : HexadecimalDigit+
    ;

fragment FloatingSuffix
    : [flFL]
    ;

fragment CharacterConstant
    : '\'' CCharSequence '\''
    | 'L\'' CCharSequence '\''
    | 'u\'' CCharSequence '\''
    | 'U\'' CCharSequence '\''
    ;

fragment CCharSequence
    : CChar+
    ;

fragment CChar
    : ~['\\\r\n]
    | EscapeSequence
    ;

fragment EscapeSequence
    : SimpleEscapeSequence
    | OctalEscapeSequence
    | HexadecimalEscapeSequence
    | UniversalCharacterName
    ;

fragment SimpleEscapeSequence
    : '\\' ['"?abfnrtv\\{}]
    ;

fragment OctalEscapeSequence
    : '\\' OctalDigit OctalDigit? OctalDigit?
    ;

fragment HexadecimalEscapeSequence
    : '\\x' HexadecimalDigit+
    ;

StringLiteral
    : EncodingPrefix? '"' SCharSequence? '"'
    ;

RawStringLiteral
    : 'r' '#' * '"'
      ( {!RawStringClosingDelimiterAhead()}? . )*?
      '"'
      ({RawStringClosingHashCount() < RawStringOpeningHashCount()}? '#')*
      {RawStringClosingHashCount() == RawStringOpeningHashCount()}?
      -> type(StringLiteral)
    ;

UnterminatedRawStringLiteral
    : 'r' '#' * '"'
      ( {!RawStringClosingDelimiterAhead()}? . )* EOF
      {ReportUnterminatedRawStringLiteral();}
      -> skip
    ;

fragment EncodingPrefix
    : 'u8'
    | 'u'
    | 'U'
    | 'L'
    ;

fragment SCharSequence
    : SChar+
    ;

fragment SChar
    : ~["\\\r\n]
    | EscapeSequence
    | '\\\n'   // Added line
    | '\\\r\n' // Added line
    ;

MultiLineMacro
    : '#' (~[\n]*? '\\' '\r'? '\n')+ ~ [\n]+ -> channel (HIDDEN)
    ;

Directive
    : '#' ~ [\n]* -> channel (HIDDEN)
    ;

AsmBlock
    : 'asm' ~'{'* '{' ~'}'* '}' -> channel(HIDDEN)
    ;

Whitespace
    : [ \t]+ -> channel(HIDDEN)
    ;

Newline
    : ('\r' '\n'? | '\n') -> channel(HIDDEN)
    ;

BlockComment
    : '/*' .*? '*/' -> channel(HIDDEN)
    ;

LineComment
    : '//' ~[\r\n]* -> channel(HIDDEN)
    ;
