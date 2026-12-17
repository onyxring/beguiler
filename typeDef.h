#pragma once
#include <string>
#include <string_view>
#include <sstream>
#include <stack>
#include <vector>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <functional>

using namespace std;

enum class eCompileContext {noContext, global, objectDef, codeBlock};

// Source location — Beguile file and line number where an AST node was parsed.
// Used to build the source map for the debugger.
struct sourceLocation {
    string file;
    int line = 0;  // 0 = unknown/not set
    int col = 0;   // where the lexer stood after the token: one past its last character
};

//base class for all elements in the language.
class abstractObject{
    public:
        string name;
        string displayName; // original-case name for error messages (empty = use 'name')
        string i6name;  // optional I6 alias: if non-empty, emitted under this name instead of 'name'
        bool i6nameAvoidsKeyword = false;   // i6name was given only because 'name' is an I6 statement keyword
        string docComment;  // user-authored doc-comment (`///` or `/** */`) preceding the declaration; rendered as Markdown in LSP hover
        bool operator == (abstractObject);
        bool isExternal = false;
        bool isPrePassStub = false; // true when registered by the pre-scanner; cleared when full pass processes the declaration
        bool isForwardReplace = false; // a pre-scan stub for a later `extend … replace emitter`: the class's own declaration doesn't overwrite it
        const string& dName() const { return displayName.empty() ? name : displayName; } // display name for error messages
        virtual void dummy(){}  //typeid requires at lease one virtual function in the base class to work
};
class expression;  // forward decl: objectDef::childrenPlacement holds parsed object references
//things defined at the global level, such as type definitions, objects, enums, and functions and global variables.
class typeDef:virtual public abstractObject{
    public:         
};
// Where a file's `#emitAfterI6Include` range begins or ends in the global list.
class emitAnchorNode : public typeDef {
    public:
        string anchor;          // the Inform 6 include the range is emitted after
        bool begins = true;
        sourceLocation src;
};
class typeInstance:virtual public abstractObject{
    public:                 
};
//members of types, including functions and variables.
class typeMember:virtual public abstractObject{   
    public:        
        bool isRequired = false;   // `required` member: each instance gets a value from itself or a class below the declaring one
};

// A `hide` directive recorded on a subtype (or `extend class`): makes an INHERITED member (or one
// operator on it) unreachable through this type's static surface. Front-end only — the underlying
// routine still exists in I6, so a cast to a base that doesn't hide it reaches it (the sound "door").
// See languageSpec.md §5.8 "Hiding Inherited Members — `hide`".
struct hiddenMember {
    std::string memberName;              // the inherited member/method name (e.g. "height", "setColor")
    std::string operatorName;            // "" = hide the whole member; else the operator token (e.g. "=", "<=>")
    std::vector<std::string> operandTypes;  // empty = all overloads; else the specific overload's operand types
    bool hasSignature = false;           // true when a parenthesised operand list was written (even if empty)
    sourceLocation src;                  // for the not-found warning + diagnostics
};

//class definitions
class classDef:public typeDef{
    public:
        sourceLocation src;
        bool isEmitterClass = false;        // true for 'emitter class': no I6 backing, emitter members only
        bool isGlobalEmitterObject = false; // true for 'emitter Foo { }': singleton emitter namespace; accessed as Foo.method(), no instances
        bool isAlias = false;               // true for 'alias Foo : Parent { }': Beguile type that dissolves to parent for emission
        bool isValue = false;               // `value class`: instances are copied; variables own one (inherited)
        bool copiesOnAssign = false;        // a reference class with a copy operator: a plain slot owns its instance
        bool isPrimitive = false;           // `primitive class`: a variable holds the value itself; no instance
        // `superposed` class: withhold the I6 `Class` directive from the source-order emit and let it
        // materialize only when a backing instance is baked for it (inside its host's create+populate,
        // or via the lazy instance→class path). A synthesized `auto {}` accessor class is auto-marked
        // superposed: it's a one-off tied to a single host member, so if the host object is itself
        // superposed-and-unused the whole thing (class + backing + object) evaporates — zero bytes.
        // Ordinary named classes stay non-superposed (emitted in source order as before).
        bool isSuperposed = false;
        // The I6 class name used in emitted output. Alias classes delegate to their first base class.
        // A class declared in Beguile is emitted as `_bglClass_<Name>`: Inform 6 keeps classes in one
        // namespace with properties, attributes, objects and routines, and a class's natural name
        // (Container, Door) is often already one of those. Extern classes keep the I6 name they bind.
        std::string i6Name() const {
            if(isAlias && !baseClasses.empty()) return baseClasses[0]->i6Name();
            if(!i6name.empty()) return i6name;
            if(isExternal || isEmitterClass || isPrimitive) return name;
            if(name.rfind("_bgl", 0) == 0) return dName();   // already in the reserved namespace
            return "_bglClass_" + dName();
        }
        vector<typeMember*> members;
        vector<classDef*> baseClasses;
        set<string> distributors;   // `distributor name;`: a call of the method with several arguments is one call for each
        // This class's positional members, in order: its own `inline` members and the inherited ones it
        // re-lists (`inline name;`). The full order is this list, then each base's (positionalMembers).
        vector<string> inlineOrder;
        // `hide` directives declared on THIS class (subclass body or `extend class`). Each blocks an
        // inherited member/operator from this type's static surface; validated post-parse (unresolved
        // → warning, dropped). Enforced at method-call / operator= / member-access resolution.
        vector<hiddenMember> hiddenMembers;
        // Named union type: `union Name = A | B { members }`. A nominal type over a structural
        // union that can carry (emitter/static) members. unionMembers holds the member type names
        // (e.g. {"string","func<void>"}); empty for ordinary classes. Represented as an emitter
        // class (no I6 backing — a union value is a bare word), so its `print()`/methods ride the
        // normal class-member dispatch, while compatibility expands it to the structural union.
        vector<string> unionMembers;
        bool isUnion() const { return !unionMembers.empty(); }
        std::string unionExpansion() const {   // "A|B|…" structural form, "" if not a union
            std::string r;
            for(size_t i = 0; i < unionMembers.size(); i++){ if(i) r += "|"; r += unionMembers[i]; }
            return r;
        }
        std::string globalDeclarationBody; // raw I6 body of 'emitter void globalDeclaration()'; emitted after each instance
        // Pool size for `class Foo[N] {...}` — reserves N statically-allocated instances at compile time.
        // 0  = not pooled (regular class).
        // >0 = sized pool (emit as `Class Foo(N)`).
        // -1 = extern marker `extern class Foo[]` — I6 owns the size; Beguile treats as pooled for new/delete checks.
        int poolSize = 0;
        // When N is given as an identifier (e.g. `class Foo[poolReserve]` where poolReserve is a
        // `Default`-declared I6 constant), poolSize is set to a positive sentinel and the identifier
        // is captured here. I6 emission uses this verbatim instead of the numeric value so callers
        // can keep pool sizes configurable through `Default` constants without touching the class decl.
        std::string poolSizeExpr;
        // Type parameters declared on this class (e.g., `class array<T>` → ["t"]).
        // Empty for non-generic classes. Stored on the classDef but NOT registered as global
        // types (that would collide with same-named instances like `Temperature t;`).
        // bglLanguageService::isClassType / getType consult parser.currentClass to recognize
        // them inside the class body; method lookup substitutes parameter→concrete at call sites.
        vector<string> typeParameters;

        // ---- class-hierarchy walks (own members first, then each base depth-first) ----
        // Every one of these requires a non-null receiver; callers guard the pointer first.

        // First member of the hierarchy for which `pred` is true — own members in declaration
        // order, then each base in `baseClasses` order, recursively. nullptr if none matches.
        typeMember* findMember(const std::function<bool(typeMember*)>& pred);
        // The class in this hierarchy whose own members hold `m` (this class first); null if none.
        classDef* declaringClass(const typeMember* m);
        // Visit EVERY member of the hierarchy in that same order, with no early exit. A member
        // reachable through two base paths is visited once per path; callers that need each
        // member at most once dedupe themselves.
        void forEachMember(const std::function<void(typeMember*)>& fn);
        // True iff `ancestor` is a STRICT (transitive) base of this class — the same class is
        // NOT its own ancestor. The single implementation behind free function isAncestorClass().
        bool hasAncestor(const classDef* ancestor) const;
        // Every strict ancestor, nearest first (breadth-first over the bases, each once).
        std::vector<classDef*> ancestorsNearestFirst() const;
        // The class in this hierarchy (self first, then bases depth-first) whose `members` holds
        // `m` by POINTER identity — i.e. the class that declares it. nullptr if no class does.
        classDef* declaringClassOf(const typeMember* m);
};
//instances of classes, including overrides
class objectDef: public typeDef{
    public:
        sourceLocation src;
        vector<typeDef*> baseClasses;
        vector<typeMember*> members;
        set<string> distributors;   // `distributor name;` in the object's body
        classDef* objectClass = nullptr; // the Beguile class this object is an instance of (if known)
        // World-model child placement: `children = { a, b, c }` in this object's body lists objects to
        // place INTO this object (i.e. set their `parent` to it). Desugared to parent-sets in a pre-emit
        // pass (synthesizeChildrenPlacement) so it reuses the compile-time positional-parent tree.
        vector<expression*> childrenPlacement;
        bool isSuperposed = false;
        // isSuperposed: withhold the object's whole `object X with …;` declaration and emit it only
        // if its name is referenced in the assembled output (same mechanism as superposed routines/
        // globals). Lets an always-declared namespace/helper object cost nothing until it is used.
};

//a parameter of a function
// Stands for the scratch that holds an argument during a lifecycle copy-in; the emitter replaces it
// with the name the `paramCopyIn.arg` builtin template gives.
inline constexpr const char* kParamArgMarker = "@@PARAMARG@@";

class paramDef:public abstractObject{
    public:
        typeDef type;
        string defaultValue;  // "" if no default; otherwise the default expression text
        string defaultSource; // the default as written, when it was one token (for hover / signature help)
        bool defaultUnparsed = false;   // pre-scan stub: defaultValue is the source text, parsed at first use
        sourceLocation defaultSrc;      // where that source text starts
        // Set by synthesizeParamBackings when the param's class copies (its `operator =` is not the
        // root's): the param owns an instance, a per-(function, param) global I6 object, and at
        // routine entry the argument is copied into it and the param pointed at it, so changes
        // inside the function don't reach the caller. Mirrors `isClassLocalWithBacking`.
        bool isClassParamWithBacking = false;
        string i6name;  // backing's I6 name when isClassParamWithBacking is true
        class functionDef* copyInOperator = nullptr;   // the `operator =` the copy-in calls
        string backingName;   // the parameter's own instance, when its class copies
        string copyInText;    // copies the argument into backingName at entry (kParamArgMarker: the scratch)
        bool isRef = false;   // `ref` parameter: refers to the argument, never copies
        string adoptOwner;    // an array parameter: the hidden local owning an array nothing else owned
        // Members of the parameter's type declared `literal` (the whole type when it is not a union):
        // an argument fitting one of them must be known at compile time.
        vector<string> literalMembers;
};

//the function body
class codeBlock:public abstractObject{
    public:

};

//a specific type of function body, containing raw I6 code to be emitted directly into the output file, without any processing by Beguile.
class i6Block:public codeBlock{
    public:
        string i6Body;
};  
//a base clase for an individual statement which appears in blocks of code
class statement:virtual public abstractObject{
    public:
        sourceLocation src;
};

//a block of statements, essentiall the body of a function
class statementBlock:public codeBlock{
    public:
        vector<statement*> statements;
};
// a parsed expression: a flat list of tokens with a resolved type.
// emitted verbatim to I6; type is used for operator/emitter dispatch.
class expression {
    public:
        virtual ~expression() = default;
        vector<string> tokens;     // raw token strings making up the expression
        string resolvedType;       // inferred Beguile type name, or "" if unknown
        string terminator;         // which terminator token ended this expression
        string defineName;         // the #define this expression is the name of, alone
        string emitterSelf;        // host text for $self when this expr is a property access
                                   // (e.g. for `o.parent` → "o"); empty for non-property-access exprs
        // A member word array read whole through a computed receiver (`((Bay)o).counts`): the receiver's
        // text, the property, and the declaration, so a for-in can walk it in place.
        string memberArrayOwner, memberArrayProp;
        class arrayDeclaration* memberArrayDecl = nullptr;
        // The routine's own array of structs the expression starts from: a chain on it is a view of its instances.
        class arrayDeclaration* viewSource = nullptr;
        bool viewIsLocal = false;   // the expression is a local that holds such a view
        // A name cast to one of its ancestors (`(Coin)t`): the text, and the type it was, so an operator
        // applied to it runs the ancestor's own.
        string upcastText, upcastFrom;
        string nullableText;   // a `?.` chain's temporary: the value it leaves, which is null when the chain stopped

        string text() const {
            string result;
            for(const string& t : tokens){
                // Translate Beguile/C operators to I6 equivalents.
                // In I6, '!' is the line-comment character, so '!=' must become '~=' (not-equal).
                // `-` then `-a` must not join into I6's decrement `--a` (likewise `+` `+`).
                if(!result.empty() && !t.empty() && (t[0] == '-' || t[0] == '+') && result.back() == t[0]) result += ' ';
                if(t == "!=") result += "~=";
                else result += t;
            }
            return result;
        }
};

// an initializer list: { expr, expr, ... }
// stored as declaredExpressionValue on a variableDeclaration; emitted type-dependently.
// Supports nested lists: { {a, b}, {c, d} } — inner lists are initializerList* in elements.
class initializerList : public expression {
    public:
        vector<expression*> elements;  // may include nested initializerList* nodes
};
// A single segment of an interpolated string: either a literal text fragment or a parsed expression.
// Used by assignment, variable declaration, and function call statements for $"..." handling.
struct interpolatedSegment {
    bool isExpr = false;
    string text;           // string segments: I6-ready literal text (no outer quotes)
    expression* expr = nullptr; // expression segments: fully parsed Beguile expression
    vector<statement*> injections; // ternary lowerings to emit before this expression segment
    // A ?: printed in place: `choice` picks which segments print (bglParser::makeChoiceSegment).
    expression* choice = nullptr;
    vector<interpolatedSegment> whenTrue, whenFalse;
};

//a type of statement which assigns a value to a variable
class assignmentStatement:public statement{
    public:
        string variableLeft; //todo: probably should have a variable table for scope
        expression* assignedExpression = nullptr;
        string emitterBody;   // raw i6 body text if operator is an emitter, else ""
        string emitterParam;  // parameter name to substitute in the body
        string emitterSelf;   // value to substitute for $self; defaults to variableLeft if empty
        string emitterProp;   // value to substitute for $prop, when the owner is an array
        vector<interpolatedSegment> interpSegments; // non-empty when RHS is $"..."
};
//a type of statement which returns a value from a function
class returnStatement:public statement{
    public:
        string returnExpression;
};
//the declaration of a variable.  This may be a global variable, an object member, or a local variable within a function.
class variableDeclaration:public typeMember, public statement, public typeDef, public typeInstance{
    public:
        typeDef type;
        bool isConst = false;
        bool foldedAtCompile = false;   // a const read where only a literal will do (an array size): its I6 Constant is then unreferenced
        // isConst: for globals, emits as I6 Constant; for class members, prevents reassignment (property still has runtime storage)
        bool isSuperposed = false;
        // isSuperposed: file-scope globals/arrays only — withhold the declaration and emit it
        // only if its name is referenced in the assembled output (same mechanism as superposed
        // routines). Lets always-loaded data (e.g. lookup tables) cost nothing unless used.
        bool isStatic = false;   // static members: class-level state, emitted as mangled I6 global
        bool isInline = false;   // `inline` member: participates (in declaration order) in the positional
                                 // form of inline object construction — `Type{ v1, v2, ... }` (§6.2.1).
        bool isAlias = false;    // type alias member: `alias name for Type;` — compile-time type reference, no I6 backing
        bool isValueAlias = false; // value alias member: `alias name = objectOrClass;` — a namespace hook, no I6 backing
        bool isNamespaceAlias() const { return isAlias || isValueAlias; }  // either form: a path through it redirects
        bool isTypeSealed = false; // `typesealed` base-class member: subclass/instance re-declarations keep this type (and warn)
        bool isLiteral = false;       // `literal` global/member/local: holds only values known at compile time
        bool literalElements = false; // `array<literal T>`: every element stored is known at compile time
        bool isAdditive = false;   // `additive` file-scope `property` decl: emits I6 `Property additive foo;`
                                   // so the slot accumulates values across the class hierarchy instead of overriding
        bool scopeEnded = false;   // a for-in loop variable after its loop: hidden from lookups, though I6 keeps the slot
        bool isSynthetic = false;  // compiler-generated local (e.g. for-in temps), not user-written; the debug
                                   // bundle marks it `synthetic` so the debugger hides it from the locals view
        // Class-typed function local with synthesized static backing: at parse time we
        // registered a global `_bglLocal_<func>_<name>` of the same type so the local is
        // a real per-instance I6 object and `localname = expr` can dispatch operator=
        // against actual field storage. Emitter must (a) skip this local from the I6
        // routine signature (it's not a routine local — it's a reference to the synthesized
        // global), and (b) emit per-call zero-init of the backing's fields at routine entry
        // so call-to-call state doesn't leak. Synthesis is gated on the LHS class having
        // stored fields AND not inheriting from `object` — tree-citizen classes keep
        // bare-int-slot semantics + reference-semantics via inherited operator=(object).
        // See languageSpec.md §9.2.1 "Class-Typed Locals and Reference Semantics".
        bool isClassLocalWithBacking = false;
        bool resetsEachPass = false;   // such a local declared in a loop body: each pass's declaration resets its fields
        string backingName;   // the local's backing instance; the local is set to it at routine entry
        bool isInstanceBacking = false;   // this global IS an instance (a local's or parameter's backing), not a variable
        bool staticHasGlobal = false;     // a static member of an owning type: its storage is a program global
        // `ref` local: the user opted in to reference semantics for this variable. Skip
        // backing synthesis, skip operator= dispatch on assignment, skip the no-operator=
        // error — every assignment is plain pointer-alias. Same I6 emission as object-
        // derived locals, but available for plain (non-tree-citizen) classes without
        // forcing the user to write `operator =` or inherit from `object`.
        bool isRefLocal = false;
        // File-scope class-typed var whose value is applied in bglInit (via operator=) rather
        // than in the I6 `global` directive: the directive must be emitted BEFORE bglInit, or
        // I6 rejects the assignment with "'=' applied to undeclared variable".
        bool needsEarlyGlobalDecl = false;
        expression* declaredExpressionValue = nullptr;
        bool claimsAfter = false;   // a set-up right after it takes the array it was given (no sweep between)
        string initEmitterBody;  // raw i6 body if operator= is an emitter, else ""
        string initEmitterParam; // parameter name to substitute in the body
        vector<interpolatedSegment> interpSegments; // non-empty when initializer is $"..."
    //virtual std::unique_ptr<typeMember> clone() const override { return std::make_unique<variableDeclaration>(*this); }
};
//a type of statement which represents a function call.
class functionCall:public statement{
    public:
        vector<paramDef*> params;
};
//a function call statement with resolved arguments, optionally backed by an emitter body
class functionCallStatement:public statement{
    public:
        string functionName;
        vector<expression*> args;      // parsed argument expressions (type in args[i]->resolvedType)
        vector<string> namedArgNames;  // parallel to args: non-empty when arg was passed as name:value
        string emitterBody;            // raw i6 body if an emitter was resolved, else ""
        vector<string> emitterParams;  // parameter names to substitute in the body
        vector<vector<interpolatedSegment>> interpSegmentsPerArg; // per-argument interpolated segments; interpSegmentsPerArg[i] is non-empty when args[i] is $"..."
        string heldPrefix, heldSuffix; // around the call: releases the temporaries its arguments hold
        vector<string> heldMarks;      // the release marks, left in heldSuffix as heldMarkPlaceholder(k)
};
//the declaration of a function.  This may be a global function, or an object member
class functionDef:public typeMember, public typeDef{
    public:
        sourceLocation src;
        // Names read as `::name` while a parameter or local of the same name is in scope. I6 has no
        // way past a local to the global, so the emitter renames those locals.
        set<string> globalEscapes;
        // Names read at file scope; a local declared afterwards under one of them is an error.
        set<string> fileScopeReads;
        // Chain/ternary temporaries as routine locals (`_bgl_tempL<k>`): k restarts at each top-level statement.
        int nextChainTemp = 0;
        int chainTempsUsed = 0;
        bool isEmitter;
        bool isExplicit = false;   // true for 'explicit emitter': conversion operator only fires at explicit cast sites
        string asI6Name;           // the name an `asI6` clause gave; overloads sharing it are told apart from it
        bool isDefault = false;    // true for 'default': expected to be overridden without requiring 'replace'
        bool isSuperposed = false; // true for 'superposed': routine is emitted into the story file ONLY if it is
                                   // referenced (called) somewhere in the final output; otherwise it evaporates.
                                   // The routine sits in superposition until a call "observes" it (see i6Emitter).
        bool isValueEmitter = false; // true for emitter values (no parens): expands inline as expression or statement
        bool isLambda = false;     // a lambda literal's lifted routine
        bool isStatic = false;     // `static` method: no receiver, so it emits as a FREE I6 routine with a
                                   // mangled name rather than a property routine on the class. Permitted on
                                   // extern/emitter classes precisely because it needs no instance backing —
                                   // this is how a bare-word type (string, float) publishes a callable.
        typeDef returnType;
        vector<paramDef*> params;
        codeBlock* body = nullptr;
        // deinit cleanup entries: {varName, deinitBody} — emitted before every return and at end of function
        vector<pair<string,string>> cleanups;
        // Calls itself directly; its parameters' and locals' instances ({backing, type}) are then
        // shared by every activation, and entrySetUp keeps the caller's field values meanwhile.
        bool callsItself = false;
        vector<pair<string,string>> ownBackings;
        string entrySetUp;
        // Counts this routine's running activations, for a routine whose own instances can hold heap arrays:
        // the collector reads those instances only while it runs.
        string runCounter;
        // Makes arrays with no owner (calls or chains returning arrays): its statements free the unclaimed ones.
        bool makesFresh = false;
        // Returns arrays: whether every one is a file-scope array (no heap result to hand over); unknown until a return.
        int returnsStatic = -1;
        pair<string,string> returnCopy;      // {instance, copy routine}: a returned value class leaves through its own instance
        // replace chaining: when this function replaces a previous definition,
        // replaced() calls in the body resolve to replacedTarget (the mangled name).
        string replacedTarget;               // mangled name of predecessor function (empty if not a replacement)
        bool replaceFoundNothing = false;    // a `replace` with no earlier function of its name to replace
        functionDef* substitutedFrom = nullptr;  // a copy with its type parameters bound: the declaration it copies
        functionDef* replacedFunc = nullptr;  // pointer to predecessor functionDef
        bool isReplacement = false;           // declared with `replace`
        bool replacedWasCalled = false;       // set when replaced() is encountered during body parsing
        bool isReplaceStub = false;           // a pre-scan stub for a `replace` declaration: it takes the name's place, not an overload
        bool isReplacedDead = false;          // true when this replaced version is unreachable (no successor calls replaced())
        // Closure captures: variables from the enclosing scope referenced by a lambda.
        // Each entry maps: {outer variable name, capture global name, type name}
        // isConstant: a `const` local with a compile-time initializer — every load writes the same
        // value, so the capture cannot go stale and still counts as `literal`.
        // localName: the lambda's own copy, loaded at entry and written back on exit, so a recursive call
        // that reloads the global can't change what this activation reads ("" for `self`).
        struct Capture { string outerName; string globalName; string typeName; bool isConstant = false; string localName;
                         const string& bodyName() const { return localName.empty() ? globalName : localName; } };
        vector<Capture> captures;

    using abstractObject::name;

};
//an individual value within an enum definition
class enumValueDef:public abstractObject{
    public:
    int value;
};
// The value an enum member takes with no explicit `= N`, given the previous member's value. A bnum
// doubles, restarting at 1 after a 0 (`none = 0, a, b` → 0, 1, 2) so later flags don't all collapse to 0.
inline int nextEnumValue(bool isBnum, int prev){
    if(!isBnum) return prev + 1;
    return prev <= 0 ? 1 : prev << 1;
}
//the declaration of an enum type
class enumDef:public typeDef{
    public:
        sourceLocation src;
        vector<enumValueDef*> namedValues;
        bool isBnum = false;          // bnum (bitwise int) vs plain enum
        enumDef* baseBnum = nullptr;  // shared-base grouping: only valid when isBnum
        // Emitter methods attached to this enum/bnum (`emitter T name(){...}` in the enum body or via
        // `extend enum`). An enum value is already a bare int word — a veneer over int — so these
        // methods inline at the call site with `$self` = the value. Held on an UNREGISTERED companion
        // emitter class so all existing method dispatch (getDispatchClass→resolveMethod) works
        // unchanged, while the companion never enters the type registry: it is un-nameable and invisible
        // to the LSP/completions. Created lazily when the first emitter member is parsed; null for a
        // plain enum (which then keeps its original no-dispatch behavior). See languageSpec enum §.
        classDef* companion = nullptr;
};

// an if statement, with a condition expression and a then-block, and an optional else-block
class ifStatement : public statement {
    public:
        expression* condition = nullptr;
        statementBlock* thenBlock = nullptr;
        statementBlock* elseBlock = nullptr;
};

// one entry in a switch case: a single value, a range (low to high), or a comparison guard
struct caseEntry {
    expression* value = nullptr;       // single value match (null if range or guard)
    expression* rangeLow = nullptr;    // range: low bound (null if not a range)
    expression* rangeHigh = nullptr;   // range: high bound (null if not a range)
    string guardCondition;             // comparison guard condition string using _bgl_sw (empty if not a guard)
};

// one arm of a switch statement; empty entries means default:
class switchCase : public abstractObject {
    public:
        vector<caseEntry> entries;
        statementBlock* body = nullptr;
};

// a switch statement
class switchStatement : public statement {
    public:
        expression* condition = nullptr;
        vector<switchCase*> cases;
        bool needsIfChain = false; // true if any case uses comparison guards or operator switch(); emit as if/else if
        // Label emitted after an if-chain lowering, the target of the `jump` a case's `break`
        // becomes. Empty when the chain contains no break (or when this is a native I6 switch,
        // whose own `break` already leaves the switch).
        string breakLabel;
        // operator switch() emitter bodies, keyed by parameter type name; used for if-chain comparisons
        map<string, string> switchEmitters; // paramType → emitter body text (with $self and param name unsubstituted)
};

// a do-until / do-while loop: do { body } until(cond) or do { body } while(cond)
// isWhile=true means the condition is negated before emitting as I6 do...until
class doStatement : public statement {
    public:
        expression* condition = nullptr;
        statementBlock* body = nullptr;
        bool isWhile = false;  // true → negate condition (do-while semantics)
};

// a while loop: while(condition) { body }
class whileStatement : public statement {
    public:
        expression* condition = nullptr;
        statementBlock* body = nullptr;
};

// a for loop: for(init; condition; increment) { body }
class forStatement : public statement {
    public:
        string initText;               // raw token text for init (before first ;)
        expression* condition = nullptr;
        string incrementText;          // raw token text for increment (before ))
        statementBlock* body = nullptr;
};

// a for-in loop: for(item in array) or for(TYPE item in array)
class forInStatement : public statement {
    public:
        string elementVar;   // iteration variable name, e.g. "item"
        string elementConversion;   // the element's conversion to the loop variable's type, @@ELEM@@ = the raw element
        string elementDefault;      // an instance holding the class's defaults, read for a slot never filled
        string arrayVar;     // array name, e.g. "scores"
        string counterVar;   // unique index variable, e.g. "_bglfi0"
        bool isByteArray = false; // true when iterating array<char> — use byte for-in template
        bool isStringForIn = false; // true when the container is a string — iterate through its class's
                                    // getLength() and operator[] emitters rather than raw buffer reads
        string stringLengthText;    // the container's getLength(), with $val = the container marker
        string stringCharText;      // the container's operator[](i), with $val/$pos = the markers
        bool isChildrenForIn = false; // true when iterating `container.children` — the world-tree
                                      // child collection; lowers to I6 `objectloop(el in <container>)`.
                                      // `arrayVar` holds the container's emitted name.
        statementBlock* body = nullptr;
        string memberBase;     // a member word array: its first element's address (`obj.&prop`)
        string memberLength;   // and its length, as the parser reads it (tracked or raw layout)
        bool viaPointer = false;   // a dotted path read as a value: a `ref` member's array, not property data
};


// a raw block of I6 text emitted directly, usable at global scope, within a function body, or as an object member
class i6RawNode : public typeDef, public statement, public typeMember {
    public:
        string text;
        // When true, `text` is emitter-generated I6 that references routine locals/params by their
        // Beguile names and MUST participate in the property-shadow rename + spill machinery (unlike a
        // user `#i6{}` block, which is verbatim). The emitter runs spillWord() over it at emit time
        // (renaming a shadowing local's value-context uses while leaving `.property` accesses intact),
        // and buildLocalRenameMap's raw-I6 "don't rename" scan skips it. Set on the runtime-field-init
        // injections hoisted out of an inline value aggregate (bakeInlineObjectAggregate, §6.2.1).
        bool cooked = false;
        // If non-empty, the node contains a sequence of raw I6 text fragments interleaved with
        // Beguile statements (each entry is either a string fragment or a pointer to a parsed
        // statement). Used by `#i6{}` blocks that contain `#bgl{}` regions at global scope —
        // the parsed Beguile statements emit inline among the raw text at emit time. When this
        // vector is empty, the emitter falls back to the plain `text` field.
        // Each entry: <textFragment, optional statement, sourceLocation for textFragment>.
        // Emitted as text first (with per-line source-map entries anchored from textSrc),
        // then statement if present. textSrc lets I6 diagnostics inside multi-line raw
        // fragments map back to specific .bgl source lines.
        struct rawPart { string text; statement* stmt; sourceLocation textSrc; };
        vector<rawPart> parts;
        // True when this node is a genuine user `#i6{ }` island (verbatim raw I6), as opposed to a
        // compiler-synthesized raw statement (loop increment, destroy call, spilled assignment, …).
        // The return-path analysis (allPathsReturn) treats a return-bearing island as a terminating
        // path, so a routine whose returns live inside opaque raw I6 doesn't demand a dead trailing
        // return.
        bool isI6Island = false;
};

// try/catch statement: structured exception handling using Z-machine @catch/@throw opcodes
class tryCatchStatement : public statement {
    public:
        int id = 0;                         // unique ID for label generation
        statementBlock* tryBody = nullptr;
        string catchVarName;                // catch variable name (e.g. "e")
        string catchVarType;                // catch variable type (e.g. "int")
        statementBlock* catchBody = nullptr;
};

// throw statement: throws a value to the nearest enclosing catch
class throwStatement : public statement {
    public:
        expression* value = nullptr;        // the thrown value expression
        vector<string> releases;            // deinits of the blocks the throw leaves, innermost first
        bool leavesRoutine = false;         // nothing in this routine catches it: its own cleanups run too
};

// An array<T> declaration — global emits as I6 Array directive; property emits inline values
class arrayDeclaration : public variableDeclaration {
    public:
        string elementType;          // the T in array<T>
        int arraySize = 0;           // N in array<T> name[N]; 0 if list-initialized
        bool isByteArray = false;    // true for array<char> — emit with -> instead of -->
        bool isRaw = false;
        // A PROMOTED member array lives in a global per owning instance and the property holds a
        // pointer to it. Addressing is then identical to a `ref` member, which is why isRefLocal
        // is set alongside this.
        bool isPromoted = false;
        bool isRepointed = false;    // a global the program assigns as a whole: a variable over its storage
        string stringInitializer;    // non-empty when initialized from "string" (I6: Array name string "...")
        string localInitSource;      // a local byte array copied, on each call, from this file-scope array
        string ownerVar;             // a local declared from a call or a step's result: the hidden local holding what it owns
        arrayDeclaration* viewOf = nullptr;
        bool staticSource = false;   // declared from a file-scope array a call returned: nothing to own   // declared from a chain on the routine's own array of structs: that array
        string copySource;           // `array<T> name = value;` local: the local holding the value, sized from it at run time
        string copyHeld;             //   and the local counting the frame words its storage took
        string copyLength;           //   or, from a member array (no address to alias), the member's length
        bool inLoop = false;         // a local declared in a loop body: each pass's declaration empties it
};

// a single grammar line: verbWord is the player's trigger word; patternTokens are I6-ready strings.
// additionalVerbWords holds any extra triggers from |-alternation in the first position
// (e.g. `{.type|.enter|.put, number, noun}` → verbWord="type", additionalVerbWords=["enter","put"]).
// When all triggers are first-occurrence in emitGrammarLines, they emit as one combined I6 Verb
// directive: `Verb 'type' 'enter' 'put' * pat -> Action;`. If any trigger is already declared (or
// the mode is Extend/Replace, which I6 only accepts one trigger word for), the emitter fans out
// to per-trigger directives.
struct grammarLine {
    string verbWord;                // raw word without quotes, e.g. "put" (emitter adds them)
    vector<string> additionalVerbWords;  // extra triggers from |-alternation in first position; empty for single-trigger lines
    vector<string> patternTokens;   // I6-ready: "'on'", "noun", "'up/p'", etc.
    string targetVerb;              // per-line verb override (multi-verb grammar objects); empty = use parent context
    int priority = 0;               // sort priority. The canonical default lives on `class verb` in BLR (_verb.bgl);
                                    // own-block lines get the verb's anchor in emitVerbObject; extend-block lines get
                                    // their block's priority during parse. 0 here is a sentinel meaning "not yet set".
    bool isOwnLine = true;          // false for extend-block and grammar-object contributions
    bool isReplaceMode = false;     // true → emit as I6 `Extend 'w' replace …` (drops existing rules for that
                                    // trigger word). Set when an extend body uses `grammar = { … }` (not `+=`).
                                    // Priority is meaningless under replace.
    bool isReverse = false;         // true → emit as I6 `* pattern -> Action reverse;` (swaps noun/second_noun
                                    // when the action receives the parsed args). Set by the trailing `reverse`
                                    // pseudo-token in the line literal: `{.give, creature, held, reverse}`.
    bool withI6Synonyms = false;    // Grouped-library-word emission control. DEFAULT (false): a line whose
                                    // trigger word belongs to a multi-word I6 verb is word-precise — it lowers
                                    // to `Extend only 'w'` (splits the word off, inherits the library grammar,
                                    // leaves the word's synonyms untouched). TRUE (the `withI6Synonyms` trailing
                                    // modifier): opt back into I6's whole-group `Extend 'w'`, spreading the line
                                    // across all the verb's synonym words. Solo/new words are plain `Extend`/
                                    // `Verb` regardless (no synonyms to spread or over-reach).
};

// a verb declaration — an objectDef of class 'verb'; holds optional action body and inline grammar
class verbObjectDef : public objectDef {
    public:
        string writtenName;                 // the name as declared, for messages
        bool isMeta = false;                // I6 meta verb (declared via `meta = true;` or `extern meta verb …`)
        int priority = 0;                   // anchor priority. Resolved in emitVerbObject from BLR's `class verb`
                                            // default, then overridden by any `priority = N;` in the verb body.
        vector<string> verbWords;           // dict words this verb claims. For extern verbs, declared via
                                            // `extern verb V { verbWords = {.w1, .w2}; }` body block; bare
                                            // `extern verb V;` defaults to {lowercased-name}. For non-extern
                                            // verbs, auto-populated from grammar lines if not explicitly set.
                                            // First entry is the primary trigger word.
        bool claimsNoWords = false;         // `extern verb V { }`: a fake action, with no words or grammar
        functionDef* doFunc = nullptr;      // action routine; I6 name = verbName + "sub"
        vector<grammarLine> grammarLines;   // inline grammar (from verb { grammar { } })
};

class grammarRuleDecl;  // forward declaration

// grammarRuleList typed member or standalone grammar object.
// As a verb member: name = "grammar", verbName = verb's action name.
// As a standalone object: verbName = target verb's action name.
class grammarRuleListDecl : public variableDeclaration {
    public:
        string verbName;                    // default verb action name (for old-style single-verb form)
        vector<grammarRuleDecl*> rules;     // grammarRule entries (each carries its own verb reference)
        vector<grammarLine> grammarLines;   // derived from rules for emitter consumption
};

// A single grammarRule member — wraps a verb reference + grammar line pair.
// Parsed from: grammarRule name = {VerbRef, {.word, TOKEN, ...}};
class grammarRuleDecl : public variableDeclaration {
    public:
        string targetVerb;       // resolved verb action name (lowercase)
        grammarLine line;        // the grammar pattern
};

// A verb synonym declaration — parsed from `synonyms = {.w1, .w2};` in an `extend` verb body.
// Emits I6's compact `Verb 'w1' 'w2' = 'anchor';` form, making the listed words TRUE ALIASES of
// the anchor verb's grammar table (unlike copied grammar lines, a later `Extend` on the anchor
// automatically flows to them). The anchor's primary trigger word is resolved at emit time from
// the verbObjectDef named by `anchorVerb`. Emitted as a globals-level node so it lands after the
// anchor's own `Verb` directive (extern anchors are pre-declared by the library).
class verbSynonymDecl : public variableDeclaration {
    public:
        string anchorVerb;              // verb action name (lowercased); primary word resolved at emit
        vector<string> synonymWords;    // I6-ready quoted dict words, e.g. "'steal'", "'grab//'"
};

// compile-time settings declared in source via a beguilerSettings { } block.
// Fields split into three categories:
//   - beguiler paths: applied immediately at parse time, not emitted to I6
//   - ICL directives: emitted as !% lines at the very top of the I6 output
class beguilerSettingsDef : public typeDef {
    public:
        // Which properties have already been assigned. Settings are FIRST-ASSIGNED-WINS, so a
        // property written once is not overwritten by a later `#beguilerSettings` block — an
        // included file cannot silently change what the including file chose. String and int
        // properties test their own "unset" sentinel; bools have none, which is why they need
        // this. A value supplied by the compiler itself (CLI) claims the property before any
        // source is read, so it wins too.
        std::set<string> assignedKeys;
        bool claim(const string& key){ return assignedKeys.insert(key).second; }
        // beguiler paths (not emitted)
        string beguiLibPath;           // overrides BEGUILE_LIB / binary-adjacent lookup
        string informBinaryPath;       // full path override for the I6 binary (from informPath property)
        string informName;             // binary filename only (from informName property); empty = use settingsStruct default
        string outputPath;             // overrides the output directory (CLI -o wins)

        // ICL directives (!% lines)
        string target;                 // !% -G (Glulx), !% -v5, !% -v8
        int release = 0;               // !% Release N;  (0 = not set)
        string serial;                 // Serial "YYMMDD"; (empty = not set; must be exactly 6 digits)
        string errorFormat;            // !% -EN  (e.g. "1" → -E1)
        bool   omitUnusedRoutines = true; // true → !% $OMIT_UNUSED_ROUTINES=1 (I6 strips unreferenced routines; keeps address-taken ones)
        vector<string> includePaths;   // unified search paths for both #include and #includeI6 resolution

        // runtime options (affect generated I6, not ICL)
        int framePoolSize = -1;        // Z-machine frame pool slot count (-1 = unset; default 64 from schema)
        bool framePoolSizeSet = false; // the program gave framePoolSize; otherwise the pool is sized from the program
        map<string, int> intSettings;  // every int setting the block gives, by lowercase key; read as #beguilerSettings.key
        map<string, string> identSettings;  // every name value the block gives (`tense = past`), both lowercase: an enum setting reads through it
        vector<pair<string, string>> settingsToCheck;   // keys not yet in the schema, with their `file:line:col`
        optional<bool> rewritePaths;   // path sep rewriting (unset = true; false only if explicitly disabled)
        bool   autoInitialize = true;  // false → BLR does NOT wrap main (replace main / [main; bglInit; _oldmain]).
                                       // Set false when another extension (e.g. orLibrary) already replaces main;
                                       // the caller then runs bglInit itself (or doesn't need it).
        bool   economy = false;        // true → opt into auto text abbreviations: after transpile, compute
                                       // optimal I6 abbreviations (inform6 -u), inject them, compile with -e.
                                       // Skipped if the source already defines its own Abbreviate directives
                                       // (respect the author's hand-tuned set). Off by default.
        bool   filterVerbSplitWarnings = true; // true → hide I6's "Verb declaration no longer has any verbs
                                       // associated" for library verbs a Beguile `Extend only` emptied.

        // blorb packaging
        bool   blorbEnabled  = false;  // true = run asset scan + blorb build
        string blorbAssetPath;         // directory to scan; default "assets" applied by schema
        string cover;                  // cover image file name in the asset folder (blorb Fspc)
        string coverDescription;       // iFiction <cover><description>: the cover's alt text
        string author;                 // iFiction: game author
        string title;                  // iFiction: game title
        string headline;               // iFiction: subtitle
        string genre;                  // iFiction: genre
        string description;            // iFiction: blurb text
        string language;               // iFiction: ISO-639 language code
        string series;                 // iFiction: series name
        int    seriesNumber = 0;       // iFiction: position in series
        string firstPublished;         // iFiction: publication date (YYYY or YYYY-MM-DD)
        string forgiveness;            // iFiction: difficulty rating
        string ifid;                   // Treaty of Babel IFID (UUID format); auto-generated if empty
};

extern typeDef emptyTDef;
extern abstractObject emptyContainer;
