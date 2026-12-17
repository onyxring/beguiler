#include "platform.h"
// ===============================================================================
// bglParserDirectives.cpp - directive + #beguilerSettings processing.
//
// Holds all `#`-prefixed directive handling plus the compile-time #if/#elif/#else
// condition evaluator.
//
// Public-facing entry points (all members of bglParser):
//   processDirective          - main dispatch for #include/#i6/#bgl/#if/#define/etc.
//   processBeguilerSettings   - parses #beguilerSettings { ... } block
//   applySchemaDefaults       - fills unset settings with defaults from beguilerSettingsType
//   processBglConditionals    - in-string ##ifdef/##ifndef inside emitter bodies
//   evaluateCondition         - compile-time condition expression evaluator
//   skipBglConditionalBlock   - skip body inside a false #if from #bgl scope
//   skipConditionalBlock      - skip body inside a false #if from top-level scope
// ===============================================================================
#include <fstream>
#include <sstream>
#include <filesystem>
#include <iostream>
#include <cctype>
#include <optional>

#include "helpers.h"
#include "settings.h"
#include "typeDef.h"
#include "bglParser.h"
#include "fileLexer.h"
#include "token.h"
#include "bglLanguageService.h"
#include "bglParserHelpers.h"

using namespace std;

// Forward declarations for free helpers defined in bglParser.cpp.
// Matches the pattern used in bglPreScanner.cpp.
string resolveIncludePath(const string& name, const string& ext, const filesystem::path& baseDir, const vector<string>& includePaths, bool outsideLibrary = false);
string rewritePathSeps(const string& path);
filesystem::path findCaseInsensitive(const filesystem::path& dir, const string& target);
filesystem::path findLibIncludeRecursive(const filesystem::path& root, const string& includeName);

// True when an include filename spans newlines — the tell-tale of a missing closing quote, which
// makes the string lexer swallow across lines (up to the next quote) into a bogus filename. Include
// filenames are always on one line, so this is unambiguously a malformed include.
static bool includeNameSpansLines(const string& n){
    return n.find('\n') != string::npos || n.find('\r') != string::npos;
}

// Substitute `##beguilerSettings.<key>` references inside a raw-I6 block with
// their compile-time values. Uses the `##` prefix that already marks Beguile-
// inside-I6 constructs (see processBglConditionals for ##if/##ifdef/##else
// /##endif in emitter bodies). String properties expand to I6 quoted strings
// ("…"), int properties to a decimal literal, bools to I6's `true` / `false`.
// The property set comes from readBeguilerSetting(), shared with the expression
// handler and `#if`, so the same keys work everywhere. Motivating use: bindings that need to hoist
// `Constant story = "…";` and `Constant headline = "…";` above the
// `#includeI6` of their I6 library — the library's Banner machinery reads
// those constants during its own include processing, so they must already
// be in scope.
static string substituteBeguilerSettingsRefs(const string& block){
    static const string marker = "##beguilersettings.";
    string out;
    out.reserve(block.size());
    size_t i = 0;
    while(i < block.size()){
        if(block[i] == '#' && i + marker.size() <= block.size() &&
           strncasecmp(block.c_str() + i, marker.c_str(), marker.size()) == 0){
            size_t keyStart = i + marker.size();
            size_t keyEnd = keyStart;
            while(keyEnd < block.size() && (isalnum((unsigned char)block[keyEnd]) || block[keyEnd] == '_')) keyEnd++;
            string key(block, keyStart, keyEnd - keyStart);
            transform(key.begin(), key.end(), key.begin(), ::tolower);
            string sv; int iv = 0; bool bv = false;
            eSettingKind kind = readBeguilerSetting(key, sv, iv, bv);
            if(kind == eSettingKind::unknown){
                out += block[i++];   // unknown key — pass through, let I6 surface the error
                continue;
            }
            // `true`/`false` are I6 constants, so a bool expands bare; a string expands quoted.
            if(kind == eSettingKind::integer)      out += to_string(iv);
            else if(kind == eSettingKind::boolean) out += (bv ? "true" : "false");
            else { out += '"'; out += sv; out += '"'; }
            i = keyEnd;
            continue;
        }
        out += block[i++];
    }
    return out;
}


// ===============================================================================
// processBglConditionals + evaluateCondition + skipBglConditionalBlock + skipConditionalBlock + processDirective
// ===============================================================================
// Evaluate ##ifdef/##ifndef/##else/##endif directives in a raw emitter body string.
// Sections guarded by a false condition are removed from the output entirely.
// Nesting is supported. The ## directives are never included in the output.
string bglParser::processBglConditionals(const string& text){
    string result;
    size_t pos = 0;

    struct Frame { bool shouldEmit; bool ifCondTrue; bool parentEmit; };
    vector<Frame> stk = {{true, true, true}};

    auto readIdent = [&]() -> string {
        string id;
        while(pos < text.size() && (isalnum((unsigned char)text[pos]) || text[pos]=='_'))
            id += (char)tolower(text[pos++]);
        return id;
    };
    auto skipSpaces = [&](){
        while(pos < text.size() && text[pos]==' ') pos++;
    };

    while(pos < text.size()){
        if(pos+1 < text.size() && text[pos]=='#' && text[pos+1]=='#'){
            pos += 2;
            string dir = readIdent();
            skipSpaces();

            if(dir == "ifdef" || dir == "ifndef"){
                // Only `##if` is valid inside emitter bodies per spec §7.2. The single-hash
                // forms `#ifdef` / `#ifndef` exist as top-level directives, but their
                // double-hash counterparts were never part of the emitter-body grammar.
                parsingError(format("'##{0}' is not valid in an emitter body: use '##if <expr>' instead", dir));
            } else if(dir == "if"){
                string condText;
                while(pos < text.size() && text[pos] != '\n' && !(text[pos] == '#' && pos+1 < text.size() && text[pos+1] == '#'))
                    condText += text[pos++];
                while(!condText.empty() && (condText.back() == ' ' || condText.back() == ';')) condText.pop_back();
                bool condTrue = evaluateCondition(condText);
                bool parent = stk.back().shouldEmit;
                stk.push_back({parent && condTrue, condTrue, parent});
            } else if(dir == "else"){
                if(stk.size() > 1){
                    bool ifWasTrue = stk.back().ifCondTrue;
                    bool parent    = stk.back().parentEmit;
                    stk.pop_back();
                    stk.push_back({parent && !ifWasTrue, !ifWasTrue, parent});
                }
            } else if(dir == "endif"){
                if(stk.size() > 1) stk.pop_back();
            } else {
                // Not a known directive — pass ##identifier through verbatim (e.g. ##VerbName in emitter bodies)
                if(stk.back().shouldEmit) result += "##" + dir;
            }
            // known directive text is never forwarded to output
        } else {
            if(stk.back().shouldEmit) result += text[pos];
            pos++;
        }
    }
    return result;
}

// Expand one emitter body at one use site. See bglParser.h for the token ordering rule.
// A global emitter emits no Inform 6 symbol, so an emitter body that names one as plain text
// fails only in Inform 6; it has to be reached through $i6Expr (§7.3.4).
void bglParser::rejectEmitterNamesInBody(const string& text, const i6Block* blk){
    // Constants Inform 6 defines itself: the body means them even when a Beguile emitter shares the name.
    static const std::set<string> i6CompilerConstants = {
        "wordsize", "target_zcode", "target_glulx", "dict_word_size", "dict_char_size", "dict_is_unicode",
        "num_attr_bytes", "gobj_ext_start", "indiv_prop_start", "float_infinity", "float_ninfinity", "float_nan"
    };
    auto isWordChar = [](char c){ return isalnum((unsigned char)c) || c == '_'; };
    for(size_t i = 0; i < text.size(); ){
        char c = text[i];
        if(c == '"' || c == '\''){                       // string or character literal
            size_t e = text.find(c, i + 1);
            i = e == string::npos ? text.size() : e + 1;
            continue;
        }
        if(c == '!'){                                    // I6 comment
            size_t e = text.find('\n', i);
            i = e == string::npos ? text.size() : e + 1;
            continue;
        }
        if(c == '$'){                                    // a $token, and a lookup token's payload
            size_t e = i + 1;
            while(e < text.size() && isWordChar(text[e])) e++;
            if(e < text.size() && text[e] == '(' && e > i + 1){
                int depth = 0;
                for(; e < text.size(); e++){
                    if(text[e] == '(') depth++;
                    else if(text[e] == ')' && --depth == 0){ e++; break; }
                }
            }
            i = e;
            continue;
        }
        if(!isWordChar(c)){ i++; continue; }
        size_t start = i;
        while(i < text.size() && isWordChar(text[i])) i++;
        if(isdigit((unsigned char)text[start])) continue;
        char prev = start > 0 ? text[start - 1] : ' ';
        if(prev == '$' || prev == '.' || prev == '#' || prev == ':' || prev == '@' || prev == '&') continue;
        string word = text.substr(start, i - start);
        transform(word.begin(), word.end(), word.begin(), ::tolower);
        if(bglLanguageService::isI6StatementKeyword(word) || i6CompilerConstants.count(word)) continue;
        rejectYieldedGlobalName(word);
        bool emitterOnly = false;
        for(typeDef* g : languageService.globals){
            if(g->name != word) continue;
            auto* fd = dynamic_cast<functionDef*>(g);
            // The body's own name is an Inform 6 word (`emitter int wordSize { WORDSIZE }`).
            if(fd == nullptr || !fd->isEmitter || fd->isExternal || fd->body == blk){ emitterOnly = false; break; }
            emitterOnly = true;
        }
        if(emitterOnly)
            parsingError(format("emitter body names emitter '{0}', which emits no Inform 6 symbol; "
                                "write $i6Expr({0}(…)) to expand it.", word));
    }
}

// The same check over an `#i6` block's text: a word that isn't one of the routine's locals or parameters.
void bglParser::rejectYieldedGlobalsInRaw(const string& text, statementBlock* body){
    auto isWordChar = [](char c){ return isalnum((unsigned char)c) || c == '_'; };
    // The locals of routines the block defines itself (`[ name a b;`, `prop [ a b;`).
    set<string> rawLocals;
    for(size_t b = text.find('['); b != string::npos; b = text.find('[', b + 1)){
        size_t semi = text.find(';', b);
        if(semi == string::npos) break;
        string head = text.substr(b + 1, semi - b - 1);
        if(head.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_ \t\r\n") != string::npos) continue;
        for(size_t k = 0; k < head.size(); ){
            if(!isWordChar(head[k])){ k++; continue; }
            size_t w = k;
            while(k < head.size() && isWordChar(head[k])) k++;
            string local = head.substr(w, k - w);
            transform(local.begin(), local.end(), local.begin(), ::tolower);
            rawLocals.insert(local);
        }
    }
    for(size_t i = 0; i < text.size(); ){
        char c = text[i];
        if(c == '"' || c == '\''){ size_t e = text.find(c, i + 1); i = e == string::npos ? text.size() : e + 1; continue; }
        if(c == '!'){ size_t e = text.find('\n', i); i = e == string::npos ? text.size() : e + 1; continue; }
        if(!isWordChar(c)){ i++; continue; }
        size_t start = i;
        while(i < text.size() && isWordChar(text[i])) i++;
        if(isdigit((unsigned char)text[start])) continue;
        char prev = start > 0 ? text[start - 1] : ' ';
        if(prev == '$' || prev == '.' || prev == '#' || prev == '@' || prev == '&') continue;
        string word = text.substr(start, i - start);
        transform(word.begin(), word.end(), word.begin(), ::tolower);
        if(currentFunc != nullptr && (qualifyFromParams(word, currentFunc) || qualifyFromBodyLocals(word, body)
                                      || qualifyFromAncestorBlocks(word, body))) continue;
        if(rawLocals.count(word)) continue;
        rejectYieldedGlobalName(word);
    }
}

// A Beguile global that yielded its name to a member (§3.11) is emitted as `_g_<name>`; raw Inform 6
// naming it by its own name would reach the member's property instead.
void bglParser::rejectYieldedGlobalName(const string& word){
    for(typeDef* g : languageService.globals){
        if(g->name != word || g->i6name.rfind("_g_", 0) != 0) continue;
        if(auto* fd = dynamic_cast<functionDef*>(g); fd && fd->isEmitter) continue;
        parsingError(format("'{0}' is emitted as '{1}', since a member holds its name; write $i6Name({0}).", word, g->i6name));
        return;
    }
}

string bglParser::expandEmitterBody(const i6Block* blk, const emitterBindings& b){
    if(blk == nullptr) return "";
    // Nesting is only reachable through $i6Expr, but the guards live here so they cover every
    // expansion path. A body already on the chain is a cycle; §7.2's "recursion is meaningless"
    // stops being self-enforcing once a body can call out.
    for(const i6Block* active : emitterExpansionChain)
        if(active == blk){
            parsingError("emitter expansion cycle: a $i6Expr chain reaches the same emitter body "
                         "again. An emitter is substituted, not called, so it cannot recurse.");
            return "";
        }
    if(emitterExpansionChain.size() >= kMaxEmitterDepth){
        parsingError(format("emitter expansion exceeded a depth of {0}: check the $i6Expr chain for "
                            "a runaway expansion.", (int)kMaxEmitterDepth));
        return "";
    }
    emitterExpansionChain.push_back(blk);
    struct popper { vector<const i6Block*>& c; ~popper(){ c.pop_back(); } } pop{emitterExpansionChain};

    string out = processBglConditionals(blk->i6Body);
    // `#error "text"` as an emitter's body: using the emitter is the error.
    if(size_t h = out.find_first_not_of(" \t\n\r"); h != string::npos && out.compare(h, 6, "#error") == 0){
        size_t q1 = out.find('"', h), q2 = out.rfind('"');
        parsingError(q1 != string::npos && q2 > q1 ? out.substr(q1 + 1, q2 - q1 - 1) : string("This can't be used here."));
        return "";
    }
    if(b.trim != emitterTrim::none){
        const char* tail = b.trim == emitterTrim::wsSemi ? " \t\n\r;" : " \t\n\r";
        size_t s = out.find_first_not_of(" \t\n\r"); if(s != string::npos) out = out.substr(s);
        size_t e = out.find_last_not_of(tail);       if(e != string::npos) out = out.substr(0, e + 1);
    }
    // $i6Expr before the plain token pass: it binds the tokens as TYPED values itself, so it has
    // to see them intact rather than already replaced by their I6 text.
    out = substituteI6Exprs(out, b);
    if(emitterBodiesChecked.insert(blk).second) rejectEmitterNamesInBody(out, blk);
    if(b.fn != nullptr)
        for(size_t i = 0; i < b.fn->params.size() && i < b.args.size(); i++)
            out = i6Emitter::replaceOperand(out, "$" + b.fn->params[i]->name, b.args[i]);
    // A declared parameter shadows the built-in token of the same name — the BLR really does write
    // `emitter void accelparam(int idx, int val)` and `emitter bool provides(property prop)`. With
    // args in hand the loop above has already consumed the token and this guard is a no-op; in the
    // deferred case it is what keeps the token intact for emit-time parameter substitution.
    auto shadowed = [&](const char* name){
        if(b.fn == nullptr) return false;
        for(paramDef* p : b.fn->params) if(p->name == name) return true;
        return false;
    };
    // $selfsub before $self: $self is a prefix of it. replaceWord's right-boundary check already
    // makes the order immaterial, but the dependency is real and worth stating.
    if(b.selfsub) out = i6Emitter::replaceWord(out, "$selfsub", *b.selfsub);
    // $action: the receiver as an action — `##Name` for a verb (its object is named apart from its
    // action), else the value itself, which a verb-typed variable or member already holds.
    if(b.self && out.find("$action") != string::npos){
        const string& recv = b.val ? *b.val : *b.self;   // a member's value, not its owner
        string act = recv, low = act;
        transform(low.begin(), low.end(), low.begin(), ::tolower);
        for(verbObjectDef* v : languageService.verbs){
            string vi6 = v->i6name; transform(vi6.begin(), vi6.end(), vi6.begin(), ::tolower);
            if(v->name == low || (!vi6.empty() && vi6 == low)){ act = "##" + v->dName(); break; }
        }
        // A value typed as a subclass of verb is the verb's object, which carries its action.
        if(act == recv && isVerbSubclass(b.selfType)){ act = "(" + act + ")._bglVerb_action"; languageService.verbActionRead = true; }
        out = i6Emitter::replaceWord(out, "$action", act);
    }
    if(b.self && !shadowed("self"))  out = i6Emitter::replaceOperand(out, "$self",  *b.self);
    if(b.val  && !shadowed("val"))   out = i6Emitter::replaceOperand(out, "$val",   *b.val);
    if(b.host && !shadowed("host"))  out = i6Emitter::replaceWord(out, "$host",  *b.host);
    // A property passed by name is kept out of the routine's local renames (a local may share its name).
    if(b.prop && *b.prop == "<$prop undefined>" && !shadowed("prop") && i6Emitter::replaceWord(out, "$prop", "") != out)
        parsingError(format("emitter '{0}' uses $prop, which is only available in an array<T> emitter.",
            b.fn != nullptr ? b.fn->dName() : string("")));
    if(b.prop && !shadowed("prop"))  out = i6Emitter::replaceWord(out, "$prop",  escapePropertyName(propertyI6Name(*b.prop)));
    if(b.cls  && !shadowed("class")) out = i6Emitter::replaceWord(out, "$class", *b.cls);
    // Lookup tokens last: their payloads are Beguile paths and operator names, never $tokens, so
    // they neither consume nor are consumed by the substitutions above.
    out = substituteI6Names(out);
    if(b.elemType) out = substituteElemOps(out, *b.elemType, b.elemContext);
    return out;
}

// Evaluate a #if / #elif boolean expression against definedSymbols.
// Supports: symbol, integer literal, string literal, #beguilerSettings.<property>,
//           !expr, expr&&expr, expr||expr, (expr),
//           and comparison operators: == != < > <= >=
// Precedence (low→high): || → && → ! → comparison → atom
// (macro system removed — emitters with ##if cover the use case)

bool bglParser::evaluateCondition(const string& expr){
    struct Eval {
        const string& s;
        size_t pos = 0;
        map<string,string>& syms;
        bglParser& p;
        bool lastWasSymbol = false;      // last atom read was a symbol name (not a literal)
        bool lastSymbolDefined = false;  // ...and that symbol was defined

        void skipWs(){ while(pos<s.size() && isspace(s[pos])) pos++; }

        // Read a value atom — returns its string representation, used for comparisons.
        // A symbol resolves to its defined value ("" → "1"), undefined → "0"; the keyword
        // values `true`/`false` resolve to "1"/"0". `lastWasSymbol` / `lastSymbolDefined`
        // record whether the atom was a symbol and whether it was defined, so a bare atom
        // in boolean position (no comparison operator) can test *definedness* rather than
        // value: `#if V` means "is V defined", while `#if V == false` compares V's value.
        string readAtom(){
            skipWs();
            lastWasSymbol = false;
            lastSymbolDefined = false;
            if(pos<s.size() && (isdigit(s[pos]) || (s[pos]=='-' && pos+1<s.size() && isdigit(s[pos+1])))){
                size_t start=pos; if(s[pos]=='-') pos++;
                while(pos<s.size() && isdigit(s[pos])) pos++;
                return s.substr(start,pos-start);
            }
            if(pos<s.size() && (isalpha(s[pos]) || s[pos]=='_')){
                size_t start=pos;
                while(pos<s.size() && (isalnum(s[pos])||s[pos]=='_')) pos++;
                string name=s.substr(start,pos-start);
                // normalize to lowercase to match stored keys
                transform(name.begin(),name.end(),name.begin(),::tolower);
                // `true` / `false` are literal boolean values (1 / 0), not symbols.
                if(name=="true")  return "1";
                if(name=="false") return "0";
                lastWasSymbol = true;
                auto it=syms.find(name);
                if(it==syms.end()) return "0";               // undefined → value 0 (lastSymbolDefined stays false)
                lastSymbolDefined = true;
                string v = it->second.empty() ? "1" : it->second; // bare #define → value 1
                if(v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);   // a string's text
                // Normalize a symbol whose value is the keyword true/false for comparisons.
                string vl=v; transform(vl.begin(),vl.end(),vl.begin(),::tolower);
                if(vl=="true")  return "1";
                if(vl=="false") return "0";
                return v;
            }
            // A quoted string is a literal atom — only useful on one side of == / !=, which is
            // where the settings properties below are compared.
            if(pos<s.size() && s[pos]=='"'){
                size_t start=++pos;
                while(pos<s.size() && s[pos]!='"') pos++;
                string v=s.substr(start,pos-start);
                if(pos<s.size()) pos++;
                return v;
            }
            // `#beguilerSettings.<property>` reads a settings property as a compile-time value,
            // the same value the expression handler would give (§15.7). Every declared property
            // is readable, so `#if #beguilerSettings.target == "z8"` and `#if
            // #beguilerSettings.economy` both work; a bool reads as 1/0 so it tests directly.
            if(pos<s.size() && s[pos]=='#'){
                size_t start=pos++;
                while(pos<s.size() && (isalnum((unsigned char)s[pos])||s[pos]=='_'||s[pos]=='.')) pos++;
                string ref=s.substr(start,pos-start);
                string lower=ref; transform(lower.begin(),lower.end(),lower.begin(),::tolower);
                const string prefix="#beguilersettings.";
                if(lower.rfind(prefix,0)!=0){
                    p.parsingError(format("'{0}' is not valid in a #if condition: the only directive reference allowed here is #beguilerSettings.<property>.", ref));
                    return "0";
                }
                string key=lower.substr(prefix.size());
                string sv; int iv=0; bool bv=false;
                switch(readBeguilerSetting(key, sv, iv, bv)){
                    case eSettingKind::integer: return to_string(iv);
                    case eSettingKind::boolean: return bv ? "1" : "0";
                    case eSettingKind::str:     return sv;
                    case eSettingKind::unknown:
                        p.parsingError(format("#beguilerSettings.{0}: unknown or unsupported property", key));
                }
                return "0";
            }
            return "0";
        }

        bool parseOr(){
            bool lhs=parseAnd();
            while(true){ skipWs();
                if(pos+1<s.size() && s[pos]=='|' && s[pos+1]=='|'){ pos+=2; bool r=parseAnd(); lhs=lhs||r; }   // parse the right side even when the left decides
                else break; }
            return lhs;
        }
        bool parseAnd(){
            bool lhs=parseNot();
            while(true){ skipWs();
                if(pos+1<s.size() && s[pos]=='&' && s[pos+1]=='&'){ pos+=2; bool r=parseNot(); lhs=lhs&&r; }
                else break; }
            return lhs;
        }
        bool parseNot(){
            skipWs();
            if(pos<s.size() && s[pos]=='!'){ pos++; return !parseNot(); }
            return parseComparison();
        }
        bool parseComparison(){
            skipWs();
            // parenthesised sub-expression
            if(pos<s.size() && s[pos]=='('){
                pos++;
                bool v=parseOr();
                skipWs();
                if(pos<s.size() && s[pos]==')') pos++;
                return v;
            }
            string lhsVal=readAtom();
            skipWs();
            // look for a comparison operator (two-char first, then one-char)
            string op;
            if(pos+1<s.size()){
                string two=s.substr(pos,2);
                if(two=="==" || two=="!=" || two=="<=" || two==">="){ op=two; pos+=2; }
            }
            if(op.empty() && pos<s.size() && (s[pos]=='<' || s[pos]=='>')){ op=string(1,s[pos]); pos++; }
            if(op.empty()){
                // No comparison operator: bare atom in boolean position.
                // A bare symbol tests DEFINEDNESS (`#if SYMBOL` == "is SYMBOL defined",
                // the #ifdef equivalent), regardless of its value. A bare numeric or
                // true/false literal tests truthiness (non-zero).
                if(lastWasSymbol) return lastSymbolDefined;
                return !lhsVal.empty() && lhsVal!="0";
            }
            skipWs();
            string rhsVal=readAtom();
            // try numeric comparison
            try{
                int lhs=stoi(lhsVal), rhs=stoi(rhsVal);
                if(op=="==") return lhs==rhs;
                if(op=="!=") return lhs!=rhs;
                if(op=="<")  return lhs<rhs;
                if(op==">")  return lhs>rhs;
                if(op=="<=") return lhs<=rhs;
                if(op==">=") return lhs>=rhs;
            } catch(...){
                // String fallback for == and !=. Case-insensitive: the operands are settings
                // values and symbol names, and Beguile is case-insensitive everywhere else —
                // `target == "z8"` must not depend on how the author spelled `Z8`.
                transform(lhsVal.begin(),lhsVal.end(),lhsVal.begin(),::tolower);
                transform(rhsVal.begin(),rhsVal.end(),rhsVal.begin(),::tolower);
                if(op=="==") return lhsVal==rhsVal;
                if(op=="!=") return lhsVal!=rhsVal;
            }
            return false;
        }
        bool parseExpr(){ return parseOr(); }
    };
    Eval e{expr, 0, definedSymbols, *this};
    bool result = e.parseExpr();
    // A condition ends at the end of its line; leftover text means statements were written on the
    // `#if` line itself (`##if DEBUG print x; ##endif`), which would otherwise just read as false.
    e.skipWs();
    string rest = expr.substr(e.pos);
    if(!rest.empty() && rest.rfind("//", 0) != 0 && rest.rfind("/*", 0) != 0)
        parsingError(format("Unexpected '{0}' in the condition '{1}'. A condition ends at the end of its "
                            "line; put the code it controls on the lines that follow.", rest, expr));
    return result;
}

// Skip tokens until ##else / ##endif at the current nesting depth (for ## compile-time conditionals).
void bglParser::skipBglConditionalBlock(abstractObject& ctx){
    int depth = 1;
    while(true){
        token t = file.getToken();
        if(t.is(eTokenType::eof)) { parsingError("Unexpected end of file inside ##ifdef block."); return; }
        if(!t.is(eTokenType::directive)) continue;
        if(t.is("##ifdef") || t.is("##ifndef")) { depth++; continue; }
        if(t.is("##endif")) { depth--; if(depth==0) return; continue; }
        if(depth==1 && t.is("##else")){
            processDirective(t, ctx);
            return;
        }
    }
}

// Skip tokens in a false #if/#elif branch until #elif (true) / #else / #endif at the current
// nesting depth. On #elif-true or #else, resume normal parsing. On #endif, done. Handles nested
// #if correctly via depth counting. Records the skipped source-line range via
// recordInactiveRange() for LSP inactive-region reporting.
void bglParser::skipConditionalBlock(abstractObject& ctx){
    int depth = 1;
    int startLine1 = file.currentLocation().line;
    while(true){
        token t = file.getToken();
        if(t.is(eTokenType::eof)) {
            recordInactiveRange(startLine1, file.currentLocation().line);
            parsingError("Unexpected end of file inside #if block.");
            return;
        }
        if(!t.is(eTokenType::directive)) continue;
        skipRawDirectiveBody(t);
        if(t.is("#if"))    { depth++; continue; }
        if(t.is("#endif")) {
            depth--;
            if(depth == 0) { recordInactiveRange(startLine1, t.src.line - 1); return; }
            continue;
        }
        if(depth == 1 && t.is("#elif")){
            // Evaluate this #elif's condition; on true, record and resume. On false, continue
            // skipping — extend the current dead range through the next terminator.
            int elifLine = t.src.line;
            string condText;
            token ct = file.getBasicToken(true);
            while(ct.isNot("\n") && ct.isNot(eTokenType::eof)){ condText += ct.value; ct = file.getBasicToken(true); }
            if(evaluateCondition(condText)) {
                recordInactiveRange(startLine1, elifLine - 1);
                openConditionals.push_back({elifLine, false});
                return;
            }
            // continue skipping — the next terminator determines the range end
        }
        if(depth == 1 && t.is("#else")){
            recordInactiveRange(startLine1, t.src.line - 1);
            openConditionals.push_back({t.src.line, true});
            return;
        }
    }
}

// Shared tail of processDirective: the directive was recognized by no case (or a case bailed out).
bool bglParser::processDirectiveUnrecognized(token directive){
    // ##VerbName is an I6 action-constant syntax that Beguile handles automatically.
    if(directive.value.rfind("##", 0) == 0){
        string verbName = directive.value.substr(2);
        return parsingError(format("'##' prefix is not valid in Beguile source. Write '{0}' directly: the '##' prefix is emitted automatically by the verb type's operator ==.", verbName));
    }
    if(directive.value == "#i6replace")
        return parsingError("'#i6replace' is not a Beguile directive. Replace an extern routine with `replace` on its "
                            "`extern` declaration, or write I6's `Replace` in an `#i6` block ahead of its definition.");
    return parsingError("Unrecognized directive '" + directive.value + "'.");
}

// #include — resolve and parse a .bgl include: quoted path (source dir + includePaths) or <name> (recursive beguiLib search).
bool bglParser::directiveInclude(token directive, abstractObject& contextObj){
    token next = file.getToken();
    // Optional include: #include ?"file" or #include ?<file> — skip silently if not found
    bool isOptional = false;
    if(next.is("?")){
        isOptional = true;
        next = file.getToken();
    }
    if(next.isString()){
        // Quoted form: search source dir + bglIncludePaths for a .bgl file
        string includeName = next.literalText();
        if(includeName.size() >= 2 && includeName.front()=='"' && includeName.back()=='"')
            includeName = includeName.substr(1, includeName.size()-2);
        if(includeNameSpansLines(includeName)){
            parsingError("#include \"...\": missing closing '\"'; the include filename must be on one line.");
            return processDirectiveUnrecognized(directive);
        }
        filesystem::path curDir = filesystem::path(file.currentLocation().file).parent_path();
        string resolved = resolveIncludePath(includeName, ".bgl", curDir, beguilerSettings.includePaths, true);
        if(!resolved.empty())
            parseFile(resolved);
        else if(!isOptional && !findLibIncludeRecursive(settings.libPath, includeName).empty())
            parsingError(format("#include: '{0}' is in the Beguile library, which is included with angle brackets: "
                                "#include <{0}>", includeName));
        else if(!isOptional)
            parsingError(format("#include: file '{0}' not found", includeName));
    } else if(next.is("<")){
        // Angle-bracket form: search lib path for sub-paths like <bindings/i6StandardLibrary>
        string includeName;
        // A library include name is always on ONE line. Guard against a missing '>': without
        // this the scan runs to EOF (or a stray '>' — e.g. inside a later `array<var>`),
        // swallowing the whole file as a bogus filename and blaming a line far from the typo.
        int includeLine = file.currentLocation().line;   // line of the `<`
        bool unterminated = false;
        token t = file.getToken();
        while(!t.is(">") && !t.is(eTokenType::eof)){
            if(file.currentLocation().line > includeLine){ unterminated = true; break; }
            includeName += t.originalValue.empty() ? t.value : t.originalValue;
            t = file.getToken();
        }
        if(t.is(eTokenType::eof)) unterminated = true;
        if(unterminated){
            parsingError(format("#include <{0}…>: missing closing '>'. An include name "
                                "must be on one line: add the '>'.", includeName));
            return processDirectiveUnrecognized(directive);   // stop this directive (don't search for a garbage filename)
        }
        // Recursive lib search: `<name>` finds name.bgl anywhere under beguiLib (files first,
        // subfolders alphabetically, depth-first); a `sub/name` prefix constrains the match to
        // a trailing parent-folder chain. So the `bindings/…` prefix is optional.
        filesystem::path libPath = findLibIncludeRecursive(settings.libPath, includeName);
        if(!libPath.empty()){
            parseFile(libPath.string());
            // Flag triggers keyed on the RESOLVED file's base name (so `<array>` and, say,
            // `<extensions/array>` both fire the same setup). Beguile is case-insensitive.
            string ciInclude = libPath.stem().string();
            transform(ciInclude.begin(), ciInclude.end(), ciInclude.begin(), ::tolower);
            if(ciInclude == "array"){
                languageService.arrayInUse = true;
            }
            else if(ciInclude == "linq"){
                // <linq> #include <array> internally (sets arrayInUse); this flag gates the LINQ-only bits.
                languageService.linqInUse = true;
            }
            else if(ciInclude == "buf"){
                languageService.bufInUse = true;
            }
        }
        else if(!isOptional)
            parsingError(format("#include: file '<{0}>' not found", includeName));
    }
    return false;
}

// #startup — collect a raw I6 body for emission inside bglInit(), deduplicated per source file.
bool bglParser::directiveStartup(token directive, abstractObject& contextObj){
    // Collect the raw I6 body for emission inside bglInit().
    // Deduplicated per source file so re-including a file doesn't register its blocks twice.
    string curFile = filesystem::absolute(file.currentLocation().file).string();
    file.getToken(token::braceOpen);
    string body = file.getRawTextThroughClosingBrace(/*isI6Content=*/true);
    if(!startupFiles.count(curFile)){
        startupFiles.insert(curFile);
        languageService.startupBlocks.push_back(body);
    }
    return false;
}

// #using — import a class or object's members into the current file's scope, walking any dotted path.
bool bglParser::directiveUsing(token directive, abstractObject& contextObj){
    // Import a class or object's members into the current file's scope.
    //   #using Class        — classes' members become visible
    //   #using object       — object's own members become visible (may include aliases)
    //   #using a.b.c        — walk the dot-path, resolving alias members along the way,
    //                         import the final class or object's members
    token first = file.getToken();
    string displayPath = first.originalValue.empty() ? first.value : first.originalValue;
    string curName = first.value;  // lowercased
    classDef*  curCls = languageService.findClass(curName);
    objectDef* curObj = nullptr;
    if(!curCls) {
        if(auto* od = languageService.findGlobalAs<objectDef>(curName)) curObj = od;
    }
    if(!curCls && !curObj){
        if(languageService.findGlobalAs<functionDef>(curName))
            return parsingError(format("#using '{0}': '{0}' is a function; #using takes a class or an object.", displayPath));
        if(languageService.findGlobalAs<variableDeclaration>(curName))
            return parsingError(format("#using '{0}': '{0}' is a variable; #using takes a class or an object.", displayPath));
        parsingWarning(format("#using '{0}': not a declared class or object; directive ignored", displayPath));
        return false;
    }
    // Walk dotted path: at each `.member`, look up member on current scope and redirect
    while(file.peekToken().is(token::period)){
        file.getToken(); // consume '.'
        token memberTok = file.getToken({eTokenType::identifier, eTokenType::dataType});
        string memberName = memberTok.value;
        displayPath += "." + (memberTok.originalValue.empty() ? memberTok.value : memberTok.originalValue);
        // Find the member in the current scope
        typeMember* found = nullptr;
        if(curCls) for(typeMember* m : curCls->members) if(m->name == memberName){ found = m; break; }
        if(!found && curObj) for(typeMember* m : curObj->members) if(m->name == memberName){ found = m; break; }
        if(!found){
            parsingWarning(format("#using '{0}': member not found; directive ignored", displayPath));
            return false;
        }
        // Only variable declarations (type references, including alias members) can be traversed
        auto* vd = dynamic_cast<variableDeclaration*>(found);
        if(!vd){
            parsingWarning(format("#using '{0}': '{1}' is not a type reference; directive ignored", displayPath, memberName));
            return false;
        }
        // Follow the member — could resolve to a class (alias target) or an object.
        // For auto members on non-emitter objects, the declared type may be "object"
        // (base class) rather than the specific target. Use the initializer expression
        // name to find the actual target first, then fall back to the type name.
        string nextType = vd->type.name;
        string initName = vd->declaredExpressionValue ? vd->declaredExpressionValue->text() : "";
        classDef*  nextCls = nullptr;
        objectDef* nextObj = nullptr;
        // Try initializer name first (most specific)
        if(!initName.empty()){
            nextCls = languageService.findClass(initName);
            if(!nextCls)
                if(auto* od = languageService.findGlobalAs<objectDef>(initName)) nextObj = od;
        }
        // Fall back to declared type name
        if(!nextCls && !nextObj){
            nextCls = languageService.findClass(nextType);
            if(!nextCls)
                if(auto* od = languageService.findGlobalAs<objectDef>(nextType)) nextObj = od;
        }
        if(!nextCls && !nextObj){
            parsingWarning(format("#using '{0}': '{1}' has type '{2}' which is not importable; directive ignored",
                displayPath, memberName, nextType));
            return false;
        }
        curCls = nextCls;
        curObj = nextObj;
    }
    // Import the final scope
    if(curCls && !curCls->isEmitterClass && !curCls->isGlobalEmitterObject && !curCls->isAlias){
        bool importable = false;
        for(typeMember* m : curCls->members){
            if(auto* fd = dynamic_cast<functionDef*>(m)){ if(fd->isStatic || fd->isEmitter) importable = true; }
            else if(auto* vd = dynamic_cast<variableDeclaration*>(m)){ if(vd->isStatic || vd->isAlias) importable = true; }
            else importable = true;
        }
        if(!importable && !curCls->members.empty())
            return parsingError(format("#using '{0}': '{0}' has only instance members, which need an object to run; "
                                       "reach them through an instance.", displayPath));
    }
    if(curCls) usingImports.push_back(curCls);
    else if(curObj) usingObjectImports.push_back(curObj);
    return false;
}

// #emitfirst — register a raw I6 block for emission ahead of everything else.
bool bglParser::directiveEmitFirst(token directive, abstractObject& contextObj){
    // Additive: every #emitfirst block contributes. Re-include cycles are protected
    // by `#once` (each BLR file that uses #emitfirst declares #once at the top), so
    // we don't dedup at this level. Multiple #emitfirst blocks in the same file —
    // common for .inf-mode with many #bgl islands — all register.
    //
    // `##beguilerSettings.<key>` references inside the raw I6 body are expanded to
    // compile-time literals at parse time (see substituteBeguilerSettingsRefs).
    file.getToken(token::braceOpen);
    string body = file.getRawTextThroughClosingBrace(/*isI6Content=*/true);
    languageService.emitFirstBlocks.push_back(substituteBeguilerSettingsRefs(body));
    return false;
}

// #emitlast — register a raw I6 block for emission after everything else.
bool bglParser::directiveEmitLast(token directive, abstractObject& contextObj){
    // Same additive policy as #emitfirst; same ##beguilerSettings.<key> expansion.
    file.getToken(token::braceOpen);
    string body = file.getRawTextThroughClosingBrace(/*isI6Content=*/true);
    languageService.emitLastBlocks.push_back(substituteBeguilerSettingsRefs(body));
    return false;
}

// #storedemitfirst — register a NAMED emit-first block, emitted only when ##triggerEmitter names it.
bool bglParser::directiveStoredEmitFirst(token directive, abstractObject& contextObj){
    // Named, deferred emit-first block. Not emitted unless a corresponding
    // ##triggerEmitter <name> annotation (in a __builtins.i6b template header
    // or a Beguile emitter body) fires during emission. Same ##beguilerSettings.<key>
    // expansion as #emitfirst. Re-registration with the same name is overwrite
    // (latest wins) — `#once` on BLR files prevents accidental shadowing within
    // a single BLR include.
    token nameTok = file.getToken(eTokenType::identifier);
    string name = nameTok.value;       // already lowercase (Beguile lexer)
    file.getToken(token::braceOpen);
    string body = file.getRawTextThroughClosingBrace(/*isI6Content=*/true);
    languageService.storedEmitFirstBlocks[name] = substituteBeguilerSettingsRefs(body);
    return false;
}

// #storedemitlast — register a NAMED emit-last block, emitted only when ##triggerEmitter names it.
bool bglParser::directiveStoredEmitLast(token directive, abstractObject& contextObj){
    // Same semantics as #storedEmitFirst but resolves at the emit-last position.
    token nameTok = file.getToken(eTokenType::identifier);
    string name = nameTok.value;
    file.getToken(token::braceOpen);
    string body = file.getRawTextThroughClosingBrace(/*isI6Content=*/true);
    languageService.storedEmitLastBlocks[name] = substituteBeguilerSettingsRefs(body);
    return false;
}

// #includei6 — emit an I6 `#include "...";`, resolving the path unless the raw @"..." form is used.
bool bglParser::directiveIncludeI6(token directive, abstractObject& contextObj){
    // Optional: #includeI6 ?"file" — skip silently if not found
    bool i6Optional = false;
    if(file.peekToken().is("?")){
        file.getToken(); // consume '?'
        i6Optional = true;
    }
    token filename = file.getToken({eTokenType::quote, eTokenType::rawQuote});
    string innerPath = filename.literalText();
    if(innerPath.size() >= 2 && innerPath.front()=='"' && innerPath.back()=='"')
        innerPath = innerPath.substr(1, innerPath.size()-2);
    if(includeNameSpansLines(innerPath)){
        parsingError("#includeI6: missing closing '\"'; the include filename must be on one line.");
        return false;
    }
    string emitPath;
    if(filename.is(eTokenType::rawQuote)){
        // Raw form `#includeI6 @"..."` — emit verbatim, no resolution, no
        // existence check, no separator rewrite. The author is telling us
        // exactly what string to hand to I6.
        emitPath = "\"" + innerPath + "\"";
    } else {
        // Resolve the file: search source dir + bglIncludePaths + i6IncludePaths (fallback)
        filesystem::path curDir = filesystem::path(file.currentLocation().file).parent_path();
        string resolved = resolveIncludePath(innerPath, "", curDir, beguilerSettings.includePaths);
        if(resolved.empty()){
            // Also try with .h extension
            resolved = resolveIncludePath(innerPath, ".h", curDir, beguilerSettings.includePaths);
        }
        if(resolved.empty()){
            if(!i6Optional)
                parsingError(format("#includeI6: file '{0}' not found", innerPath));
            return false;
        }
        if(isI6PatchFile(resolved)){
            parsingError(format("#includeI6: '{0}' is a patch; merge it with #mergeI6", innerPath));
            return false;
        }
        // Emit with the resolved absolute path
        emitPath = "\"" + rewritePathSeps(resolved) + "\"";
    }
    string nodeText = format("#include {0};", emitPath);
    // Claim the pre-scan stub if present (preserves source ordering in output)
    bool claimed = false;
    for(typeDef* g : languageService.globals){
        if(auto* raw = dynamic_cast<i6RawNode*>(g)){
            if(raw->isPrePassStub && raw->text.find("#include") == 0){
                // Match by the original filename since the stub was registered with the unresolved path
                string stubPath = raw->text;
                size_t q1 = stubPath.find('"'), q2 = stubPath.rfind('"');
                if(q1 != string::npos && q2 > q1){
                    string stubFile = stubPath.substr(q1+1, q2-q1-1);
                    // Match if the stub filename ends with the original include name.
                    // Raw `@"..."` stubs were stored verbatim, so skip the sep rewrite
                    // — applying it would mismatch e.g. `foo\bar` vs `foo/bar`.
                    string matchKey = filename.is(eTokenType::rawQuote) ? innerPath : rewritePathSeps(innerPath);
                    if(stubFile.find(matchKey) != string::npos){
                        raw->text = nodeText;
                        raw->isPrePassStub = false;
                        claimed = true;
                        break;
                    }
                }
            }
        }
    }
    if(!claimed){
        i6RawNode& node = *(new i6RawNode());
        node.text = nodeText;
        languageService.globals.push_back(&node);
    }
    return false;
}

// #mergei6 — apply a unified diff to the Inform 6 files it names, for the whole build. Nothing is
// emitted here: the patched copies are written with the output and searched before the originals.
bool bglParser::directiveMergeI6(token directive, abstractObject& contextObj){
    bool optional = false;
    if(file.peekToken().is("?")){
        file.getToken();
        optional = true;
    }
    token filename = file.getToken(eTokenType::quote);
    string name = filename.literalText();
    if(name.size() >= 2 && name.front()=='"' && name.back()=='"')
        name = name.substr(1, name.size()-2);
    if(includeNameSpansLines(name)){
        parsingError("#mergeI6: missing closing '\"'; the patch filename must be on one line.");
        return false;
    }
    filesystem::path curDir = filesystem::path(file.currentLocation().file).parent_path();
    string resolved;
    for(const char* ext : {"", ".patch", ".diff"}){
        resolved = resolveIncludePath(name, ext, curDir, beguilerSettings.includePaths);
        if(!resolved.empty()) break;
    }
    if(resolved.empty()){
        languageService.i6Patches.merges.push_back({file.currentLocation().file, directive.src.line, "", {}});
        if(!optional) parsingError(format("#mergeI6: patch '{0}' not found", name));
        return false;
    }
    i6PatchSet::merge& rec = languageService.i6Patches.merges.emplace_back();
    rec.sourceFile = file.currentLocation().file;
    rec.line = directive.src.line;
    string err = languageService.i6Patches.applyPatchFile(resolved, curDir.string(), beguilerSettings.includePaths, &rec, optional);
    if(!err.empty()) parsingError("#mergeI6: " + err);
    return false;
}

// #define / #redef — define a preprocessor symbol; #define rejects a redefinition, #redef overwrites.
// #defineI6 is #define that also emits the symbol to I6 as a Constant, ahead of any library include.
bool bglParser::directiveDefine(token directive, abstractObject& contextObj){
    bool isRedef = directive.is("#redef");
    token sym = file.getToken(eTokenType::identifier);
    // optional value on the same line — skip horizontal whitespace only (not newlines)
    while(file.peekChar() == ' ' || file.peekChar() == '\t') file.readChar();
    token val = file.getBasicToken(true);
    string valStr;
    // A trailing comment is not the value (`#define CHEATS   // on`).
    if(val.is(eTokenType::comment)){
        while(val.isNot("\n") && val.isNot(eTokenType::eof)) val = file.getBasicToken(true);
    }
    if(val.is("="))
        parsingError(format("'{0} {1}' takes its value without '=': `{0} {1} value`.", directive.value,
                            sym.originalValue.empty() ? sym.value : sym.originalValue));
    if(val.isNot("\n") && val.isNot(eTokenType::eof)){
        valStr = val.value;
        // consume rest of line
        token rest = file.getBasicToken(true);
        while(rest.isNot("\n") && rest.isNot(eTokenType::eof)) rest = file.getBasicToken(true);
    }
    // A `#declare`d symbol is immutable — neither form may touch it.
    if(declaredSymbols.count(sym.value))
        parsingError(format("'{0} {1}' cannot redefine '{1}': it was declared with '#declare' (immutable)", directive.value, sym.value));
    // `#define` errors if the symbol is already defined; `#redef` overwrites silently.
    if(!isRedef && definedSymbols.count(sym.value))
        parsingError(format("'#define {0}' redefines a symbol that is already defined; use '#redef {0}' to intentionally redefine it", sym.value));
    definedSymbols[sym.value] = valStr;
    if(directive.is("#definei6")){
        string name = sym.originalValue.empty() ? sym.value : sym.originalValue;
        string i6Val = valStr.empty() ? "" : " " + valStr;
        languageService.emitFirstBlocks.push_back("Constant " + name + i6Val + ";");
        if(!valStr.empty()) i6DefinedSymbols[sym.value] = name;
    } else i6DefinedSymbols.erase(sym.value);
    return false;
}

// #declare — order-independent, immutable define, hoisted by the pre-scan and visible to every #if.
bool bglParser::directiveDeclare(token directive, abstractObject& contextObj){
    // Order-independent, immutable define: visible to every `#if` regardless of where it
    // appears (hoisted from the pre-scan). Value is optional (bare = boolean flag). Already
    // collected by the pre-scan; re-declaring with a different value, or shadowing a #define,
    // is an error.
    token sym = file.getToken(eTokenType::identifier);
    while(file.peekChar() == ' ' || file.peekChar() == '\t') file.readChar();
    token val = file.getBasicToken(true);
    string valStr;
    // A trailing comment is not the value (`#define CHEATS   // on`).
    if(val.is(eTokenType::comment)){
        while(val.isNot("\n") && val.isNot(eTokenType::eof)) val = file.getBasicToken(true);
    }
    if(val.isNot("\n") && val.isNot(eTokenType::eof)){
        valStr = val.value;
        token rest = file.getBasicToken(true);
        while(rest.isNot("\n") && rest.isNot(eTokenType::eof)) rest = file.getBasicToken(true);
    }
    auto existing = declaredSymbols.find(sym.value);
    if(existing != declaredSymbols.end() && existing->second != valStr)
        parsingError(format("'#declare {0}' conflicts with an earlier '#declare {0}' of a different value", sym.value));
    declaredSymbols[sym.value] = valStr;
    definedSymbols[sym.value]  = valStr;
    return false;
}

// #if — evaluate the condition text and either skip the block or hand off a directive the scan stopped on.
bool bglParser::directiveIf(token directive, abstractObject& contextObj){
    // Collect condition text up to end of line, optional `;` no-op, EOF, or the
    // start of the next #-directive. Single-line forms like `#if cond; …; #endif`
    // and `#if cond #includeI6 … #endif` both parse correctly. When stopping on
    // a #-directive, hand it off to processDirective recursively.
    string condText;
    token t = file.getBasicToken(true);
    bool stoppedOnDirective = false;
    while(t.isNot("\n") && t.isNot(";") && t.isNot(eTokenType::eof)){
        // getBasicToken hands back a bare `#`; the directive name is the token after it. A `#`
        // normally means the next directive has started — except `#beguilerSettings.<prop>`,
        // which is a value inside the condition (§15.7).
        if(t.value == "#"){
            token name = file.getBasicToken(true);
            string dir = "#" + name.value;
            transform(dir.begin(), dir.end(), dir.begin(), ::tolower);
            if(dir == "#beguilersettings"){ condText += dir; t = file.getBasicToken(true); continue; }
            t.value = dir;
            t.tokenType = eTokenType::directive;
            stoppedOnDirective = true;
            break;
        }
        condText += t.value;
        t = file.getBasicToken(true);
    }
    if(!evaluateCondition(condText))
        skipConditionalBlock(contextObj);
    else {
        openConditionals.push_back({directive.src.line, false});
        if(stoppedOnDirective) processDirective(t, contextObj);
    }
    return false;
}

// Skip a taken branch's alternatives up to its `#endif`, rejecting an `#elif` or `#else` after its `#else`.
void bglParser::skipToEndif(token& directive, bool sawElse){
    const string from = directive.value;
    int startLine1 = directive.src.line + 1;  // first line after the directive
    int depth = 1;
    int endLine1 = startLine1;
    while(depth > 0){
        token t = file.getToken();
        if(t.is(eTokenType::eof)) { parsingError(format("Unexpected end of file inside {0} block.", from)); return; }
        if(t.is(eTokenType::directive)) skipRawDirectiveBody(t);
        if(t.is("#if"))    depth++;
        if(t.is("#endif")) { depth--; if(depth == 0) endLine1 = t.src.line - 1; }
        if(depth == 1 && (t.is("#elif") || t.is("#else"))){
            if(sawElse) parsingError(format("'{0}' can't follow '#else': '#else' is the last branch of its '#if'.", t.value));
            if(t.is("#else")) sawElse = true;
        }
    }
    recordInactiveRange(startLine1, endLine1);
}

// #elif — reached only when a prior branch was true, so skip to the matching #endif.
bool bglParser::directiveElif(token directive, abstractObject& contextObj){
    if(openConditionals.empty()) return parsingError("'#elif' has no '#if' before it.");
    bool inElse = openConditionals.back().inElse;
    openConditionals.pop_back();
    if(inElse) parsingError("'#elif' can't follow '#else': '#else' is the last branch of its '#if'.");
    skipToEndif(directive, false);
    return false;
}

// #else — reached only when a prior branch was true, so skip to the matching #endif.
bool bglParser::directiveElse(token directive, abstractObject& contextObj){
    if(openConditionals.empty()) return parsingError("'#else' has no '#if' before it.");
    bool inElse = openConditionals.back().inElse;
    openConditionals.pop_back();
    if(inElse) parsingError("'#else' can't follow '#else': '#else' is the last branch of its '#if'.");
    skipToEndif(directive, true);
    return false;
}

// ##else — reached only when the preceding ##ifdef/##ifndef branch was true, so skip to ##endif.
bool bglParser::directiveBglElse(token directive, abstractObject& contextObj){
    // reached only when the preceding ##ifdef/##ifndef branch was TRUE — skip to ##endif
    int depth = 1;
    while(depth > 0){
        token t = file.getToken();
        if(t.is(eTokenType::eof)) { parsingError("Unexpected end of file inside ##else block."); return false; }
        if(t.is("##ifdef") || t.is("##ifndef")) depth++;
        if(t.is("##endif")) depth--;
    }
    return false;
}

// Install an i6RawNode at the current context: into the function body when one exists, otherwise
// into globals, claiming the pre-scan placeholder whose source location matches so source order
// is preserved.
void bglParser::installI6Node(i6RawNode* node, statementBlock* body, const sourceLocation& i6DirLoc){
    node->isI6Island = true;   // genuine user #i6{} island (verbatim raw I6)
    if(body != nullptr){
        body->statements.push_back(node);
    } else {
        // Claim the pre-scan placeholder whose SOURCE LOCATION matches this directive.
        // Matching by location (not "first unclaimed") prevents an earlier-parsed #i6 —
        // one the pre-scanner skipped because it sat behind a `#if` whose condition was
        // `#define`d later in the file — from stealing this block's slot and displacing
        // it to the end (which silently mis-ordered raw I6 such as `#i6 replace X;`).
        // Fall back to appending (never first-unclaimed): the only unmatched case is a
        // block the pre-scanner skipped, which has no reserved slot to claim.
        bool claimed = false;
        for(size_t i = 0; i < languageService.globals.size(); i++){
            if(auto* raw = dynamic_cast<i6RawNode*>(languageService.globals[i])){
                if(raw->isPrePassStub && raw->text == "#i6_placeholder"
                   && raw->src.file == i6DirLoc.file && raw->src.line == i6DirLoc.line){
                    languageService.globals[i] = node;
                    claimed = true;
                    break;
                }
            }
        }
        if(!claimed) languageService.globals.push_back(node);
    }
}

// #i6 single-line form (`#i6 <rest of line>`): the raw text to end of line becomes one i6RawNode.
bool bglParser::directiveI6SingleLine(token t, statementBlock* body, const sourceLocation& i6DirLoc){
    // Single-line variant: read raw chars to end of line. No #bgl support here —
    // a single-line I6 statement is too small to need it.
    i6RawNode* node = new i6RawNode();
    node->src = file.currentLocation();
    node->text = t.value;
    char c = file.readChar();
    while(c != '\n' && c != EOF){ node->text += c; c = file.readChar(); }
    node->text = resolveIslandTokens(node->text, currentFunc, body);
    installI6Node(node, body, i6DirLoc);
    return false;
}

// #i6 block form (`#i6 { ... }`): alternating raw-I6 chunks and embedded #bgl{} regions, appended to
// the enclosing function body or accumulated into one composite node at global scope.
bool bglParser::directiveI6Block(statementBlock* body, abstractObject& contextObj, const sourceLocation& i6DirLoc){
    // Multi-line block: alternate between raw-I6 chunks and embedded #bgl{} regions.
    // Each #bgl{} is parsed as Beguile statements (code-block mode — declarations
    // disallowed) and appended in source order, so the emission preserves the natural
    // interleaving between raw I6 and Beguile.
    //
    // Inside a function body, raw chunks become i6RawNodes and bgl statements push
    // directly into body->statements. At global scope, both are accumulated into a
    // single composite i6RawNode whose `parts` vector preserves the interleaving for
    // emit-time rendering — Beguile statements assume a code-block context, so we
    // synthesize one (lambdaOuterFunc / activeBlockStack) for the duration of the parse.
    i6RawNode* compositeNode = nullptr;
    functionDef* synthFunc = nullptr;
    statementBlock* synthBody = nullptr;
    if(body == nullptr){
        compositeNode = new i6RawNode();
        synthFunc = new functionDef();
        synthFunc->name = "__bgl_inline_block";
        synthBody = new statementBlock();
        synthFunc->body = synthBody;
        openCompileContext(eCompileContext::codeBlock, synthBody);
    }
    string accumulatedRaw;  // accumulating raw text between/around #bgl statements (global scope)
    sourceLocation accumulatedRawSrc;  // src of the FIRST char of accumulatedRaw (preserved across appends)
    int depth = 1;
    while(depth > 0){
        eBglDirective directive = eBglDirective::NotFound;
        // Capture source position before reading the raw segment so the resulting
        // i6RawNode's `src` reflects where this chunk begins in the .bgl file. Used
        // by the emitter to anchor per-source-line entries in the source map, so I6
        // diagnostics inside the raw block remap accurately to the .bgl line.
        sourceLocation segStart = file.currentLocation();
        string segment = resolveIslandTokens(file.getRawTextUntilCloseOrBgl(directive, depth, depth),
                                             currentFunc, body);
        rejectYieldedGlobalsInRaw(segment, body);
        if(body != nullptr){
            if(!segment.empty()){
                i6RawNode* node = new i6RawNode();
                node->src = segStart;
                node->text = segment;
                installI6Node(node, body, i6DirLoc);
            }
        } else {
            if(accumulatedRaw.empty()) accumulatedRawSrc = segStart;
            accumulatedRaw += segment;
        }
        if(directive != eBglDirective::NotFound){
            // Slice 1: all three directives (#bgl / #bglDecl / #bglStmt) route to the
            // existing loose-statement parser inside `#i6{}` regions of `.bgl` files.
            // TODO (later slice): decide whether `#bglDecl` is even valid here, since
            // file-scope declarations belong outside the surrounding `#i6{}` block.
            (void)directive;
            statementBlock* targetBody = body != nullptr ? body : synthBody;
            // Two forms (matching #i6):
            //   #bgl{ stmts… }  — multi-line, terminated by matching `}`
            //   #bgl stmt;…     — single-line, terminated by newline
            // The single-line form must have its `{` (if any) on the same source line
            // as `#bgl`; a newline before any non-whitespace puts us into single-line.
            string bglContent;
            sourceLocation hereLoc = file.currentLocation();
            bool isMultiLine = false;
            {
                // Skip space/tab on the same line, looking for `{`. Don't cross newlines.
                while(file.peekChar() == ' ' || file.peekChar() == '\t') file.readChar();
                if(file.peekChar() == '{'){
                    file.readChar();
                    isMultiLine = true;
                }
            }
            if(isMultiLine){
                // We consumed the `{` ourselves, so balance braceDepth for the
                // decrement that getRawTextThroughClosingBrace will perform.
                file.braceDepth++;
                bglContent = file.getRawTextThroughClosingBrace();
            } else {
                // Single-line: read raw chars to end of line. The newline itself is
                // part of the surrounding I6 stream, so don't consume it here.
                char c = file.peekChar();
                while(c != '\n' && c != (char)EOF){
                    file.readChar();
                    bglContent += c;
                    c = file.peekChar();
                }
            }
            // Sub-parse via an in-memory stream so getToken() drives Beguile parsing
            // over the bgl content with normal line tracking. Skip whitespace and
            // check for stream EOF before calling into getToken — the lexer treats a
            // raw EOF inside a non-global compile context as an error, but in our
            // case end-of-bgl-content is a normal terminator.
            abstractObject& subContext = (compositeNode != nullptr) ? *(abstractObject*)synthFunc : contextObj;
            size_t stmtCountBefore = targetBody->statements.size();
            // Use the original file path verbatim so editor click-to-navigate works
            // on errors fired during the sub-parse. The virtual stream's startLine
            // is the source line of `#bgl`, so reported line numbers map back correctly.
            file.openText(bglContent, hereLoc.file, hereLoc.line);
            bool savedLoose = looseIdentifierMode;
            looseIdentifierMode = true;
            try {
                while(true){
                    file.bleedSpaces();
                    if(file.peekChar() == (char)EOF) break;
                    token nt = file.getToken();
                    if(nt.is(eTokenType::eof)) break;
                    if((nt.is(eTokenType::dataType) || nt.value == "auto" || nt.value == "var")
                       && (file.peekToken().is(eTokenType::name) || file.peekToken().is(eTokenType::identifier)
                           || file.peekToken().value == "<"))
                    { currentStatementSrc = sourceLocation{};   // report at the declaration, not the enclosing routine
                        parsingError("A Beguile island can't declare a variable: list it among the enclosing I6 routine's locals."); }
                    // processStatementDispatch returns true when it consumes a stray
                    // `}` — shouldn't happen in well-formed bgl content, but guard anyway.
                    if(processStatementDispatch(nt, subContext)) break;
                }
            } catch(...) { looseIdentifierMode = savedLoose; file.close(); throw; }
            looseIdentifierMode = savedLoose;
            file.close();
            // Global-scope: move newly-parsed statements into the composite node's
            // parts list, attaching the accumulated raw text in front of the first.
            if(compositeNode != nullptr){
                bool firstStatement = true;
                for(size_t i = stmtCountBefore; i < targetBody->statements.size(); i++){
                    statement* s = targetBody->statements[i];
                    string lead = firstStatement ? accumulatedRaw : "";
                    sourceLocation leadSrc = firstStatement ? accumulatedRawSrc : sourceLocation{};
                    compositeNode->parts.push_back({lead, s, leadSrc});
                    firstStatement = false;
                }
                if(firstStatement){
                    // No statements were parsed — nothing to anchor accumulatedRaw to;
                    // it will be picked up by the next iteration's segment handling.
                } else {
                    accumulatedRaw.clear();
                    accumulatedRawSrc = {};
                }
                // Drop them from synthBody so the next sub-parse starts fresh.
                targetBody->statements.resize(stmtCountBefore);
            }
        }
    }
    // Global-scope: install the composite node, with any trailing raw text appended.
    if(compositeNode != nullptr){
        closeCompileContext(eCompileContext::codeBlock);
        if(!accumulatedRaw.empty()){
            if(compositeNode->parts.empty()){
                compositeNode->text = accumulatedRaw;
                compositeNode->src = accumulatedRawSrc;
            } else {
                compositeNode->parts.push_back({accumulatedRaw, nullptr, accumulatedRawSrc});
            }
        }
        installI6Node(compositeNode, body, i6DirLoc);
    }
    return false;
}

// #i6 — raw I6 escape hatch, in either its single-line or its `{ ... }` block form.
bool bglParser::directiveI6(token directive, abstractObject& contextObj){
    functionDef* func = dynamic_cast<functionDef*>(&contextObj);
    statementBlock* body = func != nullptr ? dynamic_cast<statementBlock*>(func->body) : nullptr;
    // Location of this #i6 directive (captured right after the `#i6` token, matching where
    // the pre-scanner stamps the placeholder's src) — used to claim the correct slot.
    sourceLocation i6DirLoc = file.currentLocation();
    token t = file.getToken();
    if(!t.is(token::braceOpen))
        return directiveI6SingleLine(t, body, i6DirLoc);
    return directiveI6Block(body, contextObj, i6DirLoc);
}

bool bglParser::processDirective(token directive, abstractObject& contextObj){

    // In a function body a directive would read as local, and none is: only the conditionals, the
    // messages and raw Inform 6 are written there.
    if(getCurrentCompileContext() == eCompileContext::codeBlock && !languageService.isInfMode){
        static const set<string> fileLevelOnly = {"#include", "#once", "#startup", "#using", "#emitfirst", "#emitlast",
            "#storedemitfirst", "#storedemitlast", "#includei6", "#mergei6", "#define", "#definei6", "#redef",
            "#declare", "#undef", "#emitafteri6include"};
        if(fileLevelOnly.count(directive.value))
            return parsingError(format("'{0}' can't be used inside a function; write it at file level.", directive.value));
    }

    token tok;
    switch(directive.chk()){
        case chk("#include"): return directiveInclude(directive, contextObj);
        case chk("#once"):{
            // Register the current file so that any future #include of it is silently skipped.
            string curFile = filesystem::canonical(filesystem::absolute(file.currentLocation().file)).string();
            onceFiles.insert(curFile);
            return false;
            break;
        }
        case chk("#startup"): return directiveStartup(directive, contextObj);
        case chk("#using"): return directiveUsing(directive, contextObj);
        case chk("#emitfirst"): return directiveEmitFirst(directive, contextObj);
        case chk("#emitlast"): return directiveEmitLast(directive, contextObj);
        case chk("#storedemitfirst"): return directiveStoredEmitFirst(directive, contextObj);
        case chk("#storedemitlast"): return directiveStoredEmitLast(directive, contextObj);
        case chk("#includei6"): return directiveIncludeI6(directive, contextObj);
        case chk("#mergei6"): return directiveMergeI6(directive, contextObj);
        case chk("#emitafteri6include"):{
            // The pre-scan marked the range; here the directive is only checked.
            token name = file.getToken();
            if(!name.is(eTokenType::quote))
                return parsingError("#emitAfterI6Include needs the Inform 6 file's name in quotes.");
            return false;
        }
        case chk("#i6"): return directiveI6(directive, contextObj);
        case chk("#define"):
        case chk("#definei6"):
        case chk("#redef"): return directiveDefine(directive, contextObj);
        case chk("#declare"): return directiveDeclare(directive, contextObj);
        case chk("#undef"):{
            token sym = file.getToken(eTokenType::identifier);
            if(declaredSymbols.count(sym.value))
                parsingError(format("'#undef {0}' is not allowed: '{0}' was declared with '#declare' (immutable)", sym.value));
            definedSymbols.erase(sym.value);
            return false;
        }
        case chk("#if"): return directiveIf(directive, contextObj);
        case chk("#elif"): return directiveElif(directive, contextObj);
        case chk("#else"): return directiveElse(directive, contextObj);
        case chk("#endif"):{
            if(openConditionals.empty()) return parsingError("'#endif' has no '#if' before it.");
            openConditionals.pop_back();
            // Nothing follows it on its line but a comment (`#endif A` is C's habit).
            for(token t = file.getBasicToken(true); t.isNot("\n") && t.isNot(eTokenType::eof); t = file.getBasicToken(true)){
                if(t.is(eTokenType::comment) || t.is(";") || all_of(t.value.begin(), t.value.end(), ::isspace)) continue;
                parsingError(format("'#endif' takes nothing after it on its line, but has '{0}'.", t.value));
                break;
            }
            return false;
        }

        // The `##` prefix marks a Beguile conditional inside text that is otherwise raw I6 — an
        // emitter body (7.4). In ordinary Beguile source there is no I6 to distinguish it from, and
        // `#if` is the conditional. These four were dispatched here anyway, which left the two
        // scopes with exactly inverted vocabularies: `##ifdef` worked here and was an error in an
        // emitter body, while `##if` worked there and was an error here. Neither appears in
        // appendix B, and 7.4 says the double-hash forms "are not valid in ordinary Beguile
        // source" — so they are rejected here, with the same directness as the emitter-body rule.
        case chk("##ifdef"):
        case chk("##ifndef"):{
            bool neg = (directive.value == "##ifndef");
            parsingError(format("'{0}' is not a Beguile directive: '##' marks a Beguile conditional "
                "inside raw I6, such as an emitter body. In Beguile source write '#if {1}SYMBOL'. To "
                "emit an Inform 6 conditional instead, put it in an '#i6' island: "
                "#i6 {{ #Ifndef SYMBOL; … #Endif; }}", directive.value, neg ? "!" : ""));
            return false;
        }
        case chk("##else"):
        case chk("##endif"):{
            parsingError(format("'{0}' is not a Beguile directive: '##' marks a Beguile conditional "
                "inside raw I6, such as an emitter body. In Beguile source the conditional is '#if' "
                "/ '#else' / '#endif'.", directive.value));
            return false;
        }

        case chk("#beguilersettings"):{
            return processBeguilerSettings();
        }
        case chk("#message"):{
            token msg = file.getToken({eTokenType::quote, eTokenType::rawQuote});
            string text = msg.literalText();
            if(text.size()>=2 && text.front()=='"' && text.back()=='"') text = text.substr(1,text.size()-2);
            cout << text << endl;
            return false;
        }
        case chk("#error"):{
            token msg = file.getToken({eTokenType::quote, eTokenType::rawQuote});
            string text = msg.literalText();
            if(text.size()>=2 && text.front()=='"' && text.back()=='"') text = text.substr(1,text.size()-2);
            std::error_code ec;
            ErrorAt atInclude(*this, file.includerOutside(filesystem::weakly_canonical(settings.libPath, ec).string()));   // a file of beguiLib speaks for the line that included it
            return parsingError(text);
        }
        case chk("#warning"):{
            token msg = file.getToken({eTokenType::quote, eTokenType::rawQuote});
            string text = msg.literalText();
            if(text.size()>=2 && text.front()=='"' && text.back()=='"') text = text.substr(1,text.size()-2);
            parsingWarning(text);
            return false;
        }
        case chk("#exit"):{
            throw exitFileSignal{};
        }
    }
    return processDirectiveUnrecognized(directive);
}

// ===============================================================================
// processBeguilerSettings + applySchemaDefaults
// ===============================================================================
bool bglParser::processBeguilerSettings(){
    if(getCurrentCompileContext() != eCompileContext::global)
        parsingError("beguilerSettings is only allowed in global context");

    // Use the global singleton — CLI-set fields take precedence; source block fills gaps.
    beguilerSettingsDef& cfg = beguilerSettings;

    // Look up the schema class for property name/type validation
    classDef* schema = languageService.findClass("beguilerSettingstype");

    file.getToken(token::braceOpen);
    token tok = file.getToken();
    while(!tok.is(token::braceClose) && !tok.is(eTokenType::eof)){
        // each entry: [<type>] <name> = <value> ;
        // Type is optional: if the second token is '=', the first is the property name.
        // Otherwise the first is the type and the second is the property name.
        token propName;
        token second = file.getToken();
        if(second.is(token::assignment)){
            propName = tok;
        } else {
            if(!tok.is(eTokenType::identifier) && !tok.isDataType())
                parsingError(format("Expected type or property name in #beguilerSettings, got '{0}'", tok.value));
            propName = second;
            file.getToken(token::assignment);
        }

        string key = propName.value; // already lowercase (lexer normalises identifiers)

        // Validate property name and look up its declared type from the schema class
        string memberType;
        if(schema){
            typeMember* m = findMemberInHierarchy(schema, [&](typeMember* tm){ return tm->name == key; });
            // An int setting an extension declares (`extend class beguilerSettingsType`) may come from an
            // include below this block: it is checked once the whole program is read.
            bool laterInt  = file.peekToken().is(eTokenType::integer);
            bool laterName = file.peekToken().is(eTokenType::identifier);
            if(!m && (laterInt || laterName)){
                cfg.settingsToCheck.push_back({propName.originalValue.empty() ? key : propName.originalValue,
                                               format("{0}:{1}:{2}: ", propName.src.file, propName.src.line,
                                                      max(1, propName.src.col - (int)(propName.originalValue.empty() ? key : propName.originalValue).size()))});
                if(laterInt) memberType = "int";
            }
            else if(!m)
                parsingError(format("Unknown beguilerSettings property '{0}'", key));
            if(auto* vd = dynamic_cast<variableDeclaration*>(m))
                memberType = vd->type.name;
        }

        // Accept dataType in addition to identifier so the qualified form
        // `eTarget.Z5` works: `eTarget` (an extern enum) is classified as a
        // dataType by the lexer, not a plain identifier.
        token val = file.getToken({eTokenType::identifier, eTokenType::dataType, eTokenType::quote, eTokenType::rawQuote, eTokenType::integer});
        // Allow optional qualified enum form: EnumType.Member — consume the dot and member, use member as value
        if((val.is(eTokenType::identifier) || val.is(eTokenType::dataType)) && file.peekToken().is(".")){
            file.getToken(".");
            token member = file.getToken(eTokenType::identifier);
            // Validate that qualifier matches the declared member type
            if(!memberType.empty() && val.value != memberType)
                parsingError(format("beguilerSettings property '{0}' expects a {1} value, got '{2}'", key,
                                    typeDisplayName(memberType), val.originalValue.empty() ? val.value : val.originalValue));
            val = member;
        }
        file.getToken(token::endStatement);

        // Type-check the value against the schema-declared member type
        if(!memberType.empty()){
            bool expectInt = (memberType == "int");
            bool expectStr = (memberType == "string");
            if(expectInt && !val.is(eTokenType::integer))
                parsingError(format("beguilerSettings property '{0}' expects an int, got '{1}'", key, val.value));
            if(expectStr && !val.isString())
                parsingError(format("beguilerSettings property '{0}' expects a string, got '{1}'", key, val.value));
            if(!expectInt && !expectStr && !val.is(eTokenType::identifier))
                parsingError(format("beguilerSettings property '{0}' expects a {1} value, got '{2}'", key,
                                    typeDisplayName(memberType), val.originalValue.empty() ? val.value : val.originalValue));
            if(auto* ed = languageService.findEnum(memberType); ed && val.is(eTokenType::identifier)){
                bool member = false;
                for(enumValueDef* ev : ed->namedValues) if(ev->name == val.value) member = true;
                if(!member)
                    parsingError(format("beguilerSettings property '{0}' expects a {1} value, got '{2}'",
                                        propName.originalValue.empty() ? key : propName.originalValue,
                                        ed->displayName.empty() ? ed->name : ed->displayName,
                                        val.originalValue.empty() ? val.value : val.originalValue));
            }
        }

        string strVal = val.value;
        if(val.isString()){
            strVal = val.is(eTokenType::rawQuote) ? val.literalText() : val.unescape(val.value);
            if(strVal.size() >= 2 && strVal.front() == '"' && strVal.back() == '"')
                strVal = strVal.substr(1, strVal.size() - 2);
        }

        // Per-property storage and semantic validation
        if(memberType == "int" && val.is(eTokenType::integer) && !cfg.intSettings.count(key))
            cfg.intSettings[key] = stoi(strVal);
        if(val.is(eTokenType::identifier) && !cfg.identSettings.count(key))
            cfg.identSettings[key] = lowerText(strVal);
        if(key == "errorformat"){
            string upper = strVal;
            transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
            if(upper != "E1" && upper != "E2")
                parsingError(format("beguilerSettings property 'errorformat' must be E1 or E2, got '{0}'", strVal));
            if(cfg.errorFormat.empty()) cfg.errorFormat = upper.substr(1); // store just the digit
        }
        else if(key == "beguilibpath"){
            // The library is read before any source but the entry file's settings, so a later block can't move it.
            filesystem::path lib = filesystem::path(rewritePathSeps(strVal));
            if(lib.is_relative()) lib = filesystem::path(file.currentLocation().file).parent_path() / lib;
            std::error_code e1, e2;
            if(!settings.libPathFromCommandLine
               && filesystem::weakly_canonical(lib, e1) != filesystem::weakly_canonical(settings.libPath, e2))
                parsingError(format("beguiLibPath can only be set in the entry file's #beguilerSettings, which is read "
                                    "before the library is; '{0}' is not the library in use.", strVal));
            if(cfg.beguiLibPath.empty()) cfg.beguiLibPath = rewritePathSeps(strVal);
        }
        else if(key == "informpath"){   if(cfg.informBinaryPath.empty()) cfg.informBinaryPath = rewritePathSeps(strVal); }
        else if(key == "informname"){   if(cfg.informName.empty())       cfg.informName = rewritePathSeps(strVal); }
        else if(key == "outputpath"){   if(cfg.outputPath.empty())       cfg.outputPath = rewritePathSeps(strVal); }
        else if(key == "includepaths"){
            // Comma-separated list, matching I6 ICL `+include_path=a,b,c` convention.
            // Whitespace around each entry is trimmed; empty entries are skipped; existing
            // entries are not duplicated.
            //
            // Regular `"..."` form: relative paths are resolved against the directory of
            // the file containing the #beguilerSettings block, then canonicalised — `..` /
            // `.` segments are collapsed and OS-appropriate separators are written, so I6
            // sees a fully-qualified path rather than something like
            // `…/cloakOfDarkness/../../inform6/puny/lib`.
            //
            // Raw `@"..."` form: emitted verbatim. No separator rewrite, no relative-path
            // resolution, no canonicalisation. Use when you need a literal path string
            // (e.g. one that already encodes a build-system substitution).
            filesystem::path settingsFileDir = filesystem::path(file.currentLocation().file).parent_path();
            if(!settingsFileDir.empty())
                settingsFileDir = filesystem::absolute(settingsFileDir);
            bool isRaw = val.is(eTokenType::rawQuote);
            size_t i = 0;
            while(i < strVal.size()){
                size_t comma = strVal.find(',', i);
                string entry = strVal.substr(i, comma == string::npos ? string::npos : comma - i);
                size_t a = entry.find_first_not_of(" \t");
                size_t b = entry.find_last_not_of(" \t");
                if(a != string::npos){
                    string path;
                    if(isRaw){
                        path = entry.substr(a, b - a + 1);
                    } else {
                        path = rewritePathSeps(entry.substr(a, b - a + 1));
                        filesystem::path pathObj(path);
                        if(pathObj.is_relative() && !settingsFileDir.empty())
                            pathObj = settingsFileDir / pathObj;
                        std::error_code ec;
                        filesystem::path canon = filesystem::weakly_canonical(pathObj, ec);
                        if(!ec) pathObj = canon;
                        if(!filesystem::is_directory(pathObj, ec))
                            parsingError(format("beguilerSettings includePaths entry '{0}' does not resolve to an existing directory ('{1}'). Use @\"...\" to emit a literal path without filesystem validation.",
                                entry.substr(a, b - a + 1), pathObj.string()));
                        path = pathObj.string();
                    }
                    if(find(cfg.includePaths.begin(), cfg.includePaths.end(), path) == cfg.includePaths.end())
                        cfg.includePaths.push_back(path);
                }
                if(comma == string::npos) break;
                i = comma + 1;
            }
        }
        else if(key == "release"){ if(cfg.release == 0) cfg.release = stoi(strVal); }
        else if(key == "serial"){
            if(cfg.serial.empty()){
                if(strVal.size() != 6 || !all_of(strVal.begin(), strVal.end(), ::isdigit))
                    parsingError("beguilerSettings property 'serial' must be exactly 6 digits (e.g. \"250328\")");
                cfg.serial = strVal;
            }
        }
        else if(key == "framepoolsize"){
            int sz = stoi(strVal);
            if(sz < 1) parsingError("beguilerSettings property 'framePoolSize' must be at least 1");
            if(cfg.framePoolSize == -1){ cfg.framePoolSize = sz; cfg.framePoolSizeSet = true; }  // -1 = unset sentinel
        }
        else if(key == "target"){
            if(languageService.getEnumType(strVal) != "etarget")
                parsingError(format("Invalid target '{0}'. Must be a value of eTarget (Glulx, Z5, or Z8).", strVal));
            if(cfg.target.empty()) cfg.target = strVal;
        }
        else if(key == "rewritepaths"){
            if(!cfg.rewritePaths.has_value()){
                if(strVal == "true")       cfg.rewritePaths = true;
                else if(strVal == "false") cfg.rewritePaths = false;
                else parsingError(format("beguilerSettings property 'rewritePaths' expects true or false, got '{0}'", strVal));
            }
        }
        else if(key == "generateblorb"){
            if(strVal != "true" && strVal != "false")
                parsingError(format("beguilerSettings property 'generateBlorb' expects true or false, got '{0}'", strVal));
            else if(cfg.claim(key)) cfg.blorbEnabled = (strVal == "true");
        }
        else if(key == "blorbassetpath"){ if(cfg.blorbAssetPath.empty()) cfg.blorbAssetPath = rewritePathSeps(strVal); }
        else if(key == "cover"){          if(cfg.cover.empty())          cfg.cover          = strVal; }
        else if(key == "coverdescription"){ if(cfg.coverDescription.empty()) cfg.coverDescription = strVal; }
        else if(key == "author"){         if(cfg.author.empty())         cfg.author         = strVal; }
        else if(key == "title"){          if(cfg.title.empty())          cfg.title          = strVal; }
        else if(key == "headline"){       if(cfg.headline.empty())       cfg.headline       = strVal; }
        else if(key == "genre"){          if(cfg.genre.empty())          cfg.genre          = strVal; }
        else if(key == "description"){    if(cfg.description.empty())    cfg.description    = strVal; }
        else if(key == "language"){       if(cfg.language.empty())       cfg.language       = strVal; }
        else if(key == "series"){         if(cfg.series.empty())         cfg.series         = strVal; }
        else if(key == "seriesnumber"){   if(cfg.seriesNumber == 0)      cfg.seriesNumber   = stoi(strVal); }
        else if(key == "firstpublished"){ if(cfg.firstPublished.empty()) cfg.firstPublished = strVal; }
        else if(key == "forgiveness"){    if(cfg.forgiveness.empty())    cfg.forgiveness    = strVal; }
        else if(key == "ifid"){           if(cfg.ifid.empty())           cfg.ifid           = strVal; }
        else if(key == "autoinitialize"){ if(cfg.claim(key)) cfg.autoInitialize = (strVal == "true"); }
        else if(key == "economy"){ if(cfg.claim(key)) cfg.economy = (strVal == "true"); }
        else if(key == "filterverbsplitwarnings"){ if(cfg.claim(key)) cfg.filterVerbSplitWarnings = (strVal == "true"); }
        else if(key == "omitunusedroutines"){ if(cfg.claim(key)) cfg.omitUnusedRoutines = (strVal == "true"); }

        tok = file.getToken();
    }

    // Apply path overrides immediately so subsequent includes use them
    // (informBinaryPath is intentionally excluded here — resolved after all parsing in beguiler.cpp)
    if(!cfg.outputPath.empty() && settings.outputPath.empty()) settings.outputPath = cfg.outputPath;

    // Define the gating symbol for the BLR main wrapper NOW (during parse, before the
    // i6StandardLibrary binding's `#if bglautoinitialize` is reached). Must be here, not in
    // applySchemaDefaults (which runs after parsing). Pass 1 (pre-scan) gets it from extractBlorbSettings.
    if(cfg.autoInitialize) definedSymbols["bglautoinitialize"] = "1";
    else                   definedSymbols.erase("bglautoinitialize");

    return false;
}

// Apply default values declared on beguilerSettingsType members to any settings fields
// that were never set by a #beguilerSettings block.  Called once after all parsing is done.
// An int setting the block names before anything declares it (an extension's, from an include below the
// block) is checked once the whole program is read. Under the language server each is its own diagnostic.
void bglParser::checkDeferredSettings(){
    classDef* schema = languageService.findClass("beguilerSettingstype");
    if(schema == nullptr) return;
    for(auto& [key, at] : beguilerSettings.settingsToCheck){
        auto* vd = dynamic_cast<variableDeclaration*>(findMemberInHierarchy(schema, [&](typeMember* tm){ return tm->name == lowerText(key); }));
        try {
            string lkey = lowerText(key);
            auto named = beguilerSettings.identSettings.find(lkey);
            if(vd == nullptr) parsingError(at + format("Unknown beguilerSettings property '{0}'", key));
            else if(auto* ed = languageService.findEnum(vd->type.name); ed && named != beguilerSettings.identSettings.end()){
                bool member = false;
                for(enumValueDef* ev : ed->namedValues) if(ev->name == named->second) member = true;
                if(!member) parsingError(at + format("beguilerSettings property '{0}' expects a {1} value, got '{2}'",
                                                     key, ed->displayName.empty() ? ed->name : ed->displayName, named->second));
            }
            else if(vd->type.name != "int" || named != beguilerSettings.identSettings.end())
                parsingError(at + format("beguilerSettings property '{0}' expects a {1} value", key, typeDisplayName(vd->type.name)));
        } catch(lspRecoverySignal&) {}
    }
    beguilerSettings.settingsToCheck.clear();
}

void bglParser::applySchemaDefaults(){
    beguilerSettingsDef& cfg = beguilerSettings;
    classDef* schema = languageService.findClass("beguilerSettingstype");
    if(!schema) return;
    checkDeferredSettings();

    for(typeMember* m : schema->members){
        variableDeclaration* vd = dynamic_cast<variableDeclaration*>(m);
        if(!vd || !vd->declaredExpressionValue) continue;

        string key = vd->name; // already lowercase
        string defVal = vd->declaredExpressionValue->text();
        // Strip surrounding quotes if the default is a string literal
        if(defVal.size() >= 2 && defVal.front()=='"' && defVal.back()=='"')
            defVal = defVal.substr(1, defVal.size()-2);

        if(key == "target"        && cfg.target.empty())       cfg.target = defVal;
        else if(key == "framepoolsize" && cfg.framePoolSize == -1) cfg.framePoolSize = stoi(defVal);
        else if(key == "errorformat"  && cfg.errorFormat.empty()){
            string upper = defVal;
            transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
            if(upper == "E1" || upper == "E2") cfg.errorFormat = upper.substr(1);
        }
        else if(key == "release"      && cfg.release == 0)         cfg.release = stoi(defVal);
        else if(key == "rewritepaths" && !cfg.rewritePaths.has_value()) cfg.rewritePaths = (defVal == "true");
        else if(key == "blorbassetpath" && cfg.blorbAssetPath.empty()) cfg.blorbAssetPath = defVal;
    }

    // Inject compile-time target symbols if not already set by extractBlorbSettings
    if(definedSymbols.find("target_glulx") == definedSymbols.end()
       && definedSymbols.find("target_zcode") == definedSymbols.end()){
        string t = cfg.target;
        transform(t.begin(), t.end(), t.begin(), ::tolower);
        if(t == "glulx")
            definedSymbols["target_glulx"] = "";
        else if(t.size() == 2 && t[0] == 'z' && isdigit(t[1]))
            definedSymbols["target_zcode"] = "";
    }
}
