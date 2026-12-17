#include "platform.h"
#include <iostream>
#include <string>
#include <string_view>
#include <sstream>
#include <vector>
#include <algorithm>
#include <map>
#include <filesystem>

#include "helpers.h"
#include "bglParser.h"
#include "bglLanguageService.h"
#include "typeDef.h"

using namespace std;

// Virtual in-memory file overlay — see bglLanguageService.h. Populated only by the LSP.
map<string, string> g_virtualBglFiles;

string virtualFileKey(const string& path){
    error_code ec;
    filesystem::path p = filesystem::absolute(path, ec);
    if(ec) p = filesystem::path(path);
    // Canonicalize the PARENT dir (which exists even when the virtual file itself does not),
    // then re-attach the filename. This makes the key agree whether the caller passes a raw
    // path or one that parseFile ran through canonical() — the latter resolves symlinks such
    // as macOS /tmp -> /private/tmp, which would otherwise miss the overlay when a stale
    // on-disk copy exists.
    filesystem::path parent = filesystem::canonical(p.parent_path(), ec);
    if(ec) parent = p.parent_path().lexically_normal();
    string s = (parent / p.filename()).lexically_normal().generic_string();
    transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

bool lookupVirtualFile(const string& path, string& out){
    if(g_virtualBglFiles.empty()) return false;   // fast path: never populated outside the LSP
    auto it = g_virtualBglFiles.find(virtualFileKey(path));
    if(it == g_virtualBglFiles.end()) return false;
    out = it->second;
    return true;
}

// Re-push a stub being filled in (registerClass/registerObject/registerEnum/...) to
// `globals` if it has been removed since pre-scan time. Background: .inf-mode pre-scan
// erases its own globals additions on each island return so source-order interleaving
// with raw-I6 compositeNodes is preserved during main parse. For .bgl files, the stub
// is still in `globals` at its pre-scan position, so this is a no-op (the find succeeds).
template <typename T>
static void rePushIfMissing(vector<typeDef*>& globals, T* existing, bool isExternal, bool atGlobalScope){
    if(!atGlobalScope || isExternal) return;
    if(find(globals.begin(), globals.end(), (typeDef*)existing) == globals.end())
        globals.push_back((typeDef*)existing);
}

typeDef emptyTDef;
beguilerSettingsDef beguilerSettings;

bool targetIsZcode(){
    const string& t = beguilerSettings.target;
    return !t.empty() && (t[0] == 'z' || t[0] == 'Z');
}

bool targetIsGlulx(){
    const string& t = beguilerSettings.target;
    return !t.empty() && (t[0] == 'g' || t[0] == 'G');
}

eSettingKind readBeguilerSetting(const string& key, string& sv, int& iv, bool& bv){
    if     (key == "title")          sv = beguilerSettings.title;
    else if(key == "author")         sv = beguilerSettings.author;
    else if(key == "headline")       sv = beguilerSettings.headline;
    else if(key == "genre")          sv = beguilerSettings.genre;
    else if(key == "description")    sv = beguilerSettings.description;
    else if(key == "language")       sv = beguilerSettings.language;
    else if(key == "series")         sv = beguilerSettings.series;
    else if(key == "firstpublished") sv = beguilerSettings.firstPublished;
    else if(key == "forgiveness")    sv = beguilerSettings.forgiveness;
    else if(key == "ifid")           sv = beguilerSettings.ifid;
    else if(key == "target")         sv = beguilerSettings.target;
    else if(key == "outputpath")     sv = beguilerSettings.outputPath;
    else if(key == "blorbassetpath") sv = beguilerSettings.blorbAssetPath;
    else if(key == "cover")          sv = beguilerSettings.cover;
    else if(key == "coverdescription") sv = beguilerSettings.coverDescription;
    else if(key == "informname")     sv = beguilerSettings.informName;
    else if(key == "informpath")     sv = beguilerSettings.informBinaryPath;
    else if(key == "beguilibpath")   sv = beguilerSettings.beguiLibPath;
    else if(key == "errorformat")    sv = beguilerSettings.errorFormat;
    else if(key == "serial")         sv = beguilerSettings.serial;
    else if(key == "includepaths"){
        // A list has no literal form, so it reads back as the ';'-joined search path — enough to
        // test or print, and it matches the order the paths are searched in.
        for(size_t i = 0; i < beguilerSettings.includePaths.size(); i++){
            if(i) sv += ";";
            sv += beguilerSettings.includePaths[i];
        }
    }
    else if(key == "release")      { iv = beguilerSettings.release;      return eSettingKind::integer; }
    else if(key == "seriesnumber") { iv = beguilerSettings.seriesNumber; return eSettingKind::integer; }
    else if(key == "framepoolsize"){
        iv = beguilerSettings.framePoolSize;
        // applySchemaDefaults() runs after parsing, so mid-parse the value may still be the -1
        // "unset" sentinel. Fall back to the schema-declared default so a read during the parse
        // resolves to what the final ICL emission will use.
        if(iv < 0) iv = languageService.getClassFieldIntDefault("beguilerSettingstype", key, 0);
        if(iv < 0) iv = 0;
        return eSettingKind::integer;
    }
    else if(key == "generateblorb" || key == "economy" || key == "autoinitialize"
         || key == "omitunusedroutines" || key == "rewritepaths" || key == "filterverbsplitwarnings"){
        bv = (key == "generateblorb")      ? beguilerSettings.blorbEnabled
           : (key == "economy")            ? beguilerSettings.economy
           : (key == "filterverbsplitwarnings") ? beguilerSettings.filterVerbSplitWarnings
           : (key == "autoinitialize")     ? beguilerSettings.autoInitialize
           : (key == "omitunusedroutines") ? beguilerSettings.omitUnusedRoutines
           :                                 beguilerSettings.rewritePaths.value_or(true); // unset = enabled
        return eSettingKind::boolean;
    }
    else if(auto it = beguilerSettings.intSettings.find(key); it != beguilerSettings.intSettings.end()){
        iv = it->second;
        return eSettingKind::integer;
    }
    else if(auto* cd = languageService.findClass("beguilerSettingstype")){
        // Any other int setting the schema declares (an extension's too): its default.
        for(typeMember* m : cd->members)
            if(auto* vd = dynamic_cast<variableDeclaration*>(m); vd && vd->name == key && vd->type.name == "int"){
                iv = languageService.getClassFieldIntDefault("beguilerSettingstype", key, 0);
                return eSettingKind::integer;
            }
        // An enum setting a library declares reads as its value's number; unset, 0.
        for(typeMember* m : cd->members)
            if(auto* vd = dynamic_cast<variableDeclaration*>(m); vd && vd->name == key)
                if(auto* ed = languageService.findEnum(vd->type.name)){
                    iv = 0;
                    if(auto named = beguilerSettings.identSettings.find(key); named != beguilerSettings.identSettings.end())
                        for(enumValueDef* ev : ed->namedValues) if(ev->name == named->second) iv = ev->value;
                    return eSettingKind::integer;
                }
        return eSettingKind::unknown;
    }
    else return eSettingKind::unknown;
    return eSettingKind::str;
}

bglLanguageService::bglLanguageService(){
    registerType("void");
    registerType("var");
    registerType("auto");
    registerType("func");
    registerType("selftype");   // the receiver's own class, bound at each call
    // intliteral, stringliteral, charliteral are now declared as extern class in __beguileCore.bgl
}
void bglLanguageService::reset(){
    // Clear all accumulated state (leak the old typeDef* — acceptable for LSP)
    objectTypes.clear();
    objectInstances.clear();
    globals.clear();
    distributors.clear();
    memberDistributors.clear();
    globalInits.clear();
    startupBlocks.clear();
    emitFirstBlocks.clear();
    emitLastBlocks.clear();
    storedEmitFirstBlocks.clear();
    storedEmitLastBlocks.clear();
    firedStoredNames.clear();
    valueElementArrays.clear();
    valueElementCopyOps.clear();
    valueSlotClasses.clear();
    verbs.clear();
    ternaryTempCount = 0;
    tryCatchNeeded = false;
    verbActionRead = false;
    tryCatchCounter = 0;
    captureCounter = 0;
    switchTempNeeded = false;
    infHeader.clear();
    infTrailer.clear();
    isInfMode = false;
    sawBglIsland = false;
    i6Patches = i6PatchSet();
    // Re-register the four base types
    registerType("void");
    registerType("var");
    registerType("auto");
    registerType("func");
    registerType("selftype");   // the receiver's own class, bound at each call
}
bool bglLanguageService::isObjectType(string name){
    if(getType(name)==emptyTDef) return false;
    return true;
}
bool bglLanguageService::isClassType(string name){
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    for(typeDef* ot : objectTypes)
        if(ot->name == name) return true;
    // Recognize type parameters of the currently-being-parsed class as types.
    // Scoped to the class body via parser.currentClass; substitution at method-lookup
    // time replaces them with concrete types, so global registration isn't required
    // (and would collide with same-named instances like `Temperature t;`).
    if(parser.getCurrentClass() != nullptr)
        for(const string& tp : parser.getCurrentClass()->typeParameters)
            if(tp == name) return true;
    return false;
}
typeDef& bglLanguageService::getType(string name){
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    for (typeDef* ot : objectTypes) {
        if(ot->name == name) return *ot;
    }
    for (typeDef* oi : objectInstances) {
        if(oi->name == name) return *oi;
    }
    // Type-parameter fallback: when `name` matches a type parameter of the currently-being-
    // parsed class, return a synthesized typeDef carrying that name. Lets callers like
    // `funcDef.returnType = getType("t")` preserve the parameter name through to the
    // method-resolution layer where substitution applies. Stored per-name in a static map
    // for stable references; allocated lazily on first request.
    if(parser.getCurrentClass() != nullptr){
        for(const string& tp : parser.getCurrentClass()->typeParameters){
            if(tp == name){
                static map<string, typeDef*> tparamSlots;
                auto it = tparamSlots.find(name);
                if(it == tparamSlots.end()){
                    typeDef* td = new typeDef();
                    td->name = name;
                    it = tparamSlots.emplace(name, td).first;
                }
                return *it->second;
            }
        }
    }
    return emptyTDef;
}

typeDef* bglLanguageService::findGlobal(const std::string& name){
    for(typeDef* g : globals)
        if(g->name == name) return g;
    return nullptr;
}

// Format a source location for "originally defined at ..." messages.
static string fmtSrc(const sourceLocation& src){
    if(src.file.empty()) return "unknown location";
    return format("{0}:{1}", src.file, src.line);
}

// Where the registered type (class, object or enum) named `name` was declared.
static string typeSrc(bglLanguageService& ls, const string& name){
    typeDef& td = ls.getType(name);
    if(auto* cd = dynamic_cast<classDef*>(&td))  return fmtSrc(cd->src);
    if(auto* od = dynamic_cast<objectDef*>(&td)) return fmtSrc(od->src);
    if(auto* ed = dynamic_cast<enumDef*>(&td))   return fmtSrc(ed->src);
    return fmtSrc({});
}

string bglLanguageService::declaredAt(const string& name){ return typeSrc(*this, name); }

bool bglLanguageService::isI6StatementKeyword(const string& name){
    static const std::set<string> keywords = {
        "box", "break", "continue", "do", "font", "for", "give", "if", "inversion", "jump", "move",
        "new_line", "objectloop", "print", "print_ret", "quit", "read", "remove", "restore", "return",
        "rfalse", "rtrue", "save", "spaces", "string", "style", "switch", "while",
        // system functions: a name I6 calls, so it can't be passed as a value
        "child", "children", "elder", "eldest", "indirect", "metaclass", "parent", "random", "sibling",
        "younger", "youngest",
        // Inform 6's built-in properties, which every object answers
        "call", "create", "recreate", "destroy", "remaining", "copy", "print_to_array",
        // grammar-token words: read as tokens in array data (`Array a --> held;`)
        "held", "multi", "multiheld", "multiexcept", "multiinside", "creature", "topic", "number", "scope", "special",
        // names Inform 6 defines before the program starts
        "nothing", "class", "routine", "glk", "sender", "sw__var", "sys__glob0", "sys__glob1", "sys__glob2",
        "temp_global", "temp__global2", "temp__global3", "temp__global4", "sys_statusline_flag",
        "wordsize", "target_zcode", "target_glulx", "dict_word_size", "dict_char_size", "dict_is_unicode",
        "num_attr_bytes", "indiv_prop_start", "gobjfield_chain", "gobjfield_name", "gobjfield_proptab",
        "gobjfield_parent", "gobjfield_sibling", "gobjfield_child", "gobj_ext_start", "gobj_total_length",
        "grammar__version", "float_infinity", "float_ninfinity", "float_nan",
        "double_hi_infinity", "double_lo_infinity", "double_hi_ninfinity", "double_lo_ninfinity",
        "double_hi_nan", "double_lo_nan"
    };
    return keywords.count(name) > 0;
}

bool bglLanguageService::isAdditiveProperty(const string& name) const {
    if(name.empty()) return false;
    for(typeDef* g : globals)
        if(auto* vd = dynamic_cast<variableDeclaration*>(g))
            if(vd->isAdditive && vd->type.name == "property" && vd->name == name) return true;
    return false;
}

bool bglLanguageService::isKnownPropertyName(const string& name) const {
    if(name.empty()) return false;
    // Free-standing `property foo;` / `extern property foo;` — registered as a global
    // variableDeclaration with type "property".
    for(typeDef* g : globals)
        if(auto* vd = dynamic_cast<variableDeclaration*>(g))
            if(vd->type.name == "property" && vd->name == name) return true;
    // Only a member that is emitted as an I6 property counts. An emitter, an alias or a static
    // member has no property, so a bare `bold` naming bgl.printRules' emitter is not one — it must
    // stay unresolved rather than be emitted as an undefined I6 name.
    auto isProperty = [&](typeMember* m){
        if(m->name != name) return false;
        if(auto* fd = dynamic_cast<functionDef*>(m)) return !fd->isEmitter && !fd->isStatic;
        if(auto* vd = dynamic_cast<variableDeclaration*>(m)) return !vd->isAlias && !vd->isValueAlias && !vd->isStatic;
        return true;
    };
    // Class members — every such member name auto-registers in I6's property table when its
    // class is emitted, so any of them is a valid `provides()` operand.
    for(typeDef* t : objectTypes){
        if(auto* cd = dynamic_cast<classDef*>(t))
            for(typeMember* m : cd->members)
                if(isProperty(m)) return true;
    }
    // Object instance members — a stand-alone `object foo { int bar; }` registers `bar`
    // in the I6 property table just like a class member would.
    for(typeDef* t : objectInstances){
        if(auto* od = dynamic_cast<objectDef*>(t))
            for(typeMember* m : od->members)
                if(isProperty(m)) return true;
    }
    return false;
}

bool bglLanguageService::isKnownClassName(const string& name) const {
    if(name.empty()) return false;
    for(typeDef* t : objectTypes)
        if(auto* cd = dynamic_cast<classDef*>(t))
            if(cd->name == name) return true;
    return false;
}

typeDef& bglLanguageService::registerType(string name){
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if(isObjectType(name))
        parser.parsingError(format("'{0}' is already defined", name));
    typeDef& baseType=*(new typeDef());
    baseType.name=name;
    objectTypes.push_back(&baseType);
    typeDef& retval=(typeDef&)getType(name);
    if(parser.getCurrentCompileContext()==eCompileContext::global && baseType.isExternal==false) globals.push_back(&retval);
    return retval;
}
enumDef& bglLanguageService::registerEnum(string name, bool isExternal, string dspName){
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if(isObjectType(name)){
        enumDef* existing = findEnum(name);
        if(existing && existing->isPrePassStub){
            existing->isPrePassStub = false;
            existing->isExternal = isExternal;
            existing->src = parser.file.currentLocation();
            if(!dspName.empty()) existing->displayName = dspName;
            rePushIfMissing(globals, existing, isExternal,
                            parser.getCurrentCompileContext() == eCompileContext::global);
            return *existing;
        }
        string loc = typeSrc(*this, name);
        parser.parsingError(format("'{0}' is already defined (originally declared at {1})", dspName.empty() ? name : dspName, loc));
    }
    enumDef& newType=*(new enumDef());
    newType.name=name;
    newType.displayName=dspName;
    newType.isExternal=isExternal;
    newType.src = parser.file.currentLocation();
    objectTypes.push_back(&newType);
    enumDef& retval=(enumDef&)getType(name);
    if(parser.getCurrentCompileContext()==eCompileContext::global && !isExternal) globals.push_back(&retval);
    return retval;
}
classDef& bglLanguageService::registerClass(string name, bool isExternal, string dspName){
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if(isObjectType(name)){
        classDef* existing = findClass(name);
        if(existing && existing->isPrePassStub){
            existing->isPrePassStub = false;
            existing->isExternal = isExternal;
            existing->src = parser.file.currentLocation();
            if(!dspName.empty()) existing->displayName = dspName;
            rePushIfMissing(globals, existing, isExternal,
                            parser.getCurrentCompileContext() == eCompileContext::global);
            return *existing;
        }
        string loc = typeSrc(*this, name);
        parser.parsingError(format("'{0}' is already defined (originally declared at {1})", dspName.empty() ? name : dspName, loc));
    }
    classDef& newType=*(new classDef());
    newType.name=name;
    newType.displayName=dspName;
    newType.isExternal=isExternal;
    newType.src = parser.file.currentLocation();
    objectTypes.push_back(&newType);
    classDef& retval=(classDef&)getType(name);
    if(parser.getCurrentCompileContext()==eCompileContext::global && !isExternal) globals.push_back(&retval);
    return retval;
}
objectDef& bglLanguageService::registerObject(string name, bool isExternal, string dspName){
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if(isObjectType(name)){
        objectDef* existing = findObjectType(name);
        if(existing && existing->isPrePassStub){
            existing->isPrePassStub = false;
            existing->isExternal = isExternal;
            existing->src = parser.file.currentLocation();
            if(!dspName.empty()) existing->displayName = dspName;
            if(isExternal && existing->i6nameAvoidsKeyword){ existing->i6name.clear(); existing->i6nameAvoidsKeyword = false; }
            rePushIfMissing(globals, existing, isExternal,
                            parser.getCurrentCompileContext() == eCompileContext::global);
            return *existing;
        }
        string loc = typeSrc(*this, name);
        parser.parsingError(format("'{0}' is already defined (originally declared at {1})", dspName.empty() ? name : dspName, loc));
    }
    objectDef& newType=*(new objectDef());
    newType.name=name;
    newType.displayName=dspName;
    newType.isExternal=isExternal;
    newType.src = parser.file.currentLocation();
    // Named like an I6 statement keyword: `jump.handler();` would read as a `jump` statement.
    if(!isExternal && isI6StatementKeyword(name)){
        newType.i6name = "_" + (dspName.empty() ? name : dspName);
        newType.i6nameAvoidsKeyword = true;
    }
    objectInstances.push_back(&newType);
    objectDef& retval=(objectDef&)getType(name);
    if(parser.getCurrentCompileContext()==eCompileContext::global && !isExternal) globals.push_back(&retval);
    return retval;
}
variableDeclaration& bglLanguageService::registerInstance(variableDeclaration& varDef){
    string lowerName = varDef.name;
    transform(lowerName.begin(), lowerName.end(), lowerName.begin(), ::tolower);
    // Check for collision with a previously registered global variable. A variable of type verb
    // (`extern verb action;`) is an Inform 6 global like any other, so it collides too.
    if(variableDeclaration* existing = findGlobalAs<variableDeclaration>(lowerName)){
        // Allow full pass to claim a pre-pass stub — replace the pointer so subclass info
        // (e.g. arrayDeclaration::elementType) is preserved in the emitted output
        if(existing->isPrePassStub){
            for(typeDef*& g : globals)
                if(g == existing){ g = &varDef; break; }
            varDef.isPrePassStub = false;
            if(varDef.i6name.empty() && existing->i6nameAvoidsKeyword){   // uses already emit the new name
                varDef.i6name = existing->i6name; varDef.i6nameAvoidsKeyword = true;
            }
            // An earlier deferred initializer that reads this global marked the stub.
            if(existing->needsEarlyGlobalDecl) varDef.needsEarlyGlobalDecl = true;
            if(existing->foldedAtCompile) varDef.foldedAtCompile = true;   // a capacity above read its value
            return varDef;
        }
        // The same extern declared again (a program binding what its library binding also binds) is that one.
        if(existing->isExternal && varDef.isExternal && existing->type.name == varDef.type.name
           && existing->isConst == varDef.isConst && dynamic_cast<arrayDeclaration*>(&varDef) == nullptr)
            return *existing;
        parser.parsingError(format("'{0}' is already defined (originally declared at {1})", varDef.name, fmtSrc(existing->src)));
    }
    // Check for collision with a registered type (class/object/enum) of the same name
    if(isObjectType(lowerName)){
        string loc = typeSrc(*this, lowerName);
        parser.parsingError(format("'{0}' is already defined as a type (originally declared at {1})", varDef.name, loc));
    }
    globals.push_back(&varDef);
    return varDef;
}

verbObjectDef& bglLanguageService::registerVerbObject(string name, bool isExternal){
    // Allow full pass to claim a pre-pass stub
    string lower = name; transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    for(verbObjectDef* v : verbs){
        if(v->name == lower && v->isPrePassStub){
            v->isPrePassStub = false;
            v->isExternal = isExternal;
            v->writtenName = name;
            v->i6name = isExternal ? "" : "_bglVerb_" + lower;
            v->src = parser.file.currentLocation();
            if(classDef* vc = findClass("verb"))
                v->objectClass = vc;
            // Re-push to globals if the pre-scan removed it (.inf-mode islands erase
            // their pre-scan additions; main pass re-pushes here at the correct
            // source-order position).
            rePushIfMissing(globals, v, isExternal,
                            parser.getCurrentCompileContext() == eCompileContext::global);
            return *v;
        }
    }
    verbObjectDef& vd = *(new verbObjectDef());
    vd.name = lower;
    vd.writtenName = name;
    vd.isExternal = isExternal;
    // The verb's object only carries its handler; the action, the grammar and `<Name>Sub` keep the
    // verb's own name. Inform 6 keeps objects in one namespace with properties, so the object takes
    // a reserved name and a verb can be called anything (`Size`, `Clear`) without meeting a member.
    if(!isExternal) vd.i6name = "_bglVerb_" + lower;
    vd.src = parser.file.currentLocation();
    if(classDef* vc = findClass("verb"))
        vd.objectClass = vc;
    verbs.push_back(&vd);
    if(!isExternal) globals.push_back(&vd);
    return vd;
}

int bglLanguageService::getClassFieldIntDefault(const string& className, const string& fieldName, int fallback){
    classDef* cd = findClass(className);
    if(!cd) return fallback;
    for(typeMember* m : cd->members){
        auto* vd = dynamic_cast<variableDeclaration*>(m);
        if(!vd || vd->name != fieldName) continue;
        if(!vd->declaredExpressionValue) return fallback;
        try { return stoi(vd->declaredExpressionValue->text()); }
        catch(...) { return fallback; }
    }
    return fallback;
}

string bglLanguageService::getEnumType(string valueName){
    transform(valueName.begin(), valueName.end(), valueName.begin(), ::tolower);
    for(typeDef* t : objectTypes){
        enumDef* e = dynamic_cast<enumDef*>(t);
        if(e != nullptr){
            for(enumValueDef* v : e->namedValues)
                if(v->name == valueName) return e->name;
        }
    }
    return "";
}

bglLanguageService languageService;