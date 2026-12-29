// A handle copied out of a field, a container element or a shared variable has two owners: the place it came from and the place it went to. Both must hold shared
// handles, because a unique_ptr cannot be copied. The earlier passes cover locals; this one covers the call
// arguments, element stores, copies into a local and returns they do not see.
#include <algorithm>

#include "facts/library_summary.h"
#include "passes/smart_pointer_analyzer.h"
#include "passes/smart_pointer_util.h"
#include "syntax/ast_walk.h"

namespace cling {

namespace {

using Params = std::vector<std::pair<std::string, std::string>>;

// One declaration a call can reach: the scope its parameters are keyed under, and the parameters.
struct Callee {
    std::string scope;
    const Params* params = nullptr;
    std::string returnType;
};

struct ClassInfo {
    std::string base;
    std::map<std::string, std::string> fields;           // name -> declared type
    std::multimap<std::string, Callee> methods;          // overloads side by side
    std::vector<Callee> constructors;
};

struct ProgramIndex {
    std::map<std::string, ClassInfo> classes;
    std::multimap<std::string, Callee> functions;

    explicit ProgramIndex(const Program& program) {
        for (const auto& stmt : program.statements) {
            if (auto fn = dynamic_cast<const FunctionDeclaration*>(stmt.get())) {
                const Callee callee{fn->name, &fn->parameters, fn->returnType};
                functions.emplace(fn->name, callee);
                if (!fn->namespaceName.empty()) functions.emplace(fn->namespaceName + "::" + fn->name, callee);
                continue;
            }
            auto cls = dynamic_cast<const ClassDeclaration*>(stmt.get());
            if (cls == nullptr) continue;
            ClassInfo info;
            info.base = cls->baseClass;
            for (const auto& member : cls->members) {
                if (auto field = dynamic_cast<const VariableDeclaration*>(member.get())) {
                    info.fields[field->identifier] = field->type;
                } else if (auto container = dynamic_cast<const ContainerDeclaration*>(member.get())) {
                    info.fields[container->identifier] = container->type;
                } else if (auto method = dynamic_cast<const MethodDeclaration*>(member.get())) {
                    if (!method->specializationArg.empty()) continue;
                    info.methods.emplace(method->name, Callee{cls->name + "::" + method->name, &method->parameters, method->returnType});
                } else if (auto ctor = dynamic_cast<const ConstructorDeclaration*>(member.get())) {
                    // A spawn job's captures are moved into the job, never shared (DanglingChecker::checkSpawnCall).
                    if (!cls->isSpawnJob) info.constructors.push_back(Callee{cls->name + "::" + ctor->name, &ctor->parameters, ""});
                }
            }
            if (!cls->namespaceName.empty()) classes[cls->namespaceName + "::" + cls->name] = info;
            classes[cls->name] = std::move(info);
        }
    }

    // The class (itself or a base) that declares field `name`; empty when none does.
    std::string ownerOfField(std::string cls, const std::string& name) const {
        for (auto it = classes.find(cls); it != classes.end(); it = classes.find(cls)) {
            if (it->second.fields.count(name) > 0) return cls;
            cls = it->second.base;
        }
        return "";
    }

    std::vector<Callee> methodsNamed(std::string cls, const std::string& name) const {
        std::vector<Callee> found;
        for (auto it = classes.find(cls); it != classes.end() && found.empty(); it = classes.find(cls)) {
            const auto range = it->second.methods.equal_range(name);
            for (auto m = range.first; m != range.second; ++m) found.push_back(m->second);
            cls = it->second.base;
        }
        return found;
    }

    std::vector<Callee> functionsNamed(const std::string& name) const {
        std::vector<Callee> found;
        const auto range = functions.equal_range(name);
        for (auto f = range.first; f != range.second; ++f) found.push_back(f->second);
        return found;
    }
};

// The name a container's element kind is recorded under: a variable or a field reached through an object.
std::string containerName(const Expression* e) {
    if (auto id = dynamic_cast<const Identifier*>(e)) return id->name;
    if (auto member = dynamic_cast<const MemberAccess*>(e)) return member->member;
    return "";
}

// Declared types inside one body, and the program around it: enough to type the expressions a handle is copied from.
struct BodyTypes {
    const ProgramIndex& index;
    std::string ownClass;                                // empty in a free function
    std::map<std::string, std::string> locals;

    std::vector<Callee> calleesOf(const FunctionCall& call) const {
        if (call.callee) {
            auto member = dynamic_cast<const MemberAccess*>(call.callee.get());
            return member == nullptr ? std::vector<Callee>{} : index.methodsNamed(typeOf(member->object.get()), member->member);
        }
        std::vector<Callee> found = index.methodsNamed(ownClass, call.function_name);
        if (found.empty()) found = index.functionsNamed(call.function_name);
        return found;
    }

    std::string typeOf(const Expression* e) const {
        if (dynamic_cast<const ThisExpression*>(e) != nullptr) return ownClass;
        if (auto id = dynamic_cast<const Identifier*>(e)) {
            auto local = locals.find(id->name);
            if (local != locals.end()) return local->second;
            return fieldType(ownClass, id->name);
        }
        if (auto member = dynamic_cast<const MemberAccess*>(e)) return fieldType(typeOf(member->object.get()), member->member);
        if (auto sub = dynamic_cast<const SubscriptExpression*>(e)) return vectorElementType(typeOf(sub->object.get()));
        if (auto neww = dynamic_cast<const NewExpression*>(e)) return neww->className;
        if (auto call = dynamic_cast<const FunctionCall*>(e)) {
            const std::vector<Callee> found = calleesOf(*call);
            return found.empty() ? std::string() : found.front().returnType;
        }
        return "";
    }

    std::string fieldType(const std::string& cls, const std::string& name) const {
        const std::string owner = index.ownerOfField(cls, name);
        return owner.empty() ? std::string() : index.classes.at(owner).fields.at(name);
    }

    // The class whose field `e` names (`h.cur`, `this.cur`, a bare `cur` in a method); empty when `e` is not a field.
    std::string fieldOwner(const Expression* e, std::string& name) const {
        if (auto id = dynamic_cast<const Identifier*>(e)) {
            name = id->name;
            return locals.count(name) > 0 ? std::string() : index.ownerOfField(ownClass, name);
        }
        if (auto member = dynamic_cast<const MemberAccess*>(e)) {
            name = member->member;
            return index.ownerOfField(typeOf(member->object.get()), name);
        }
        return "";
    }
};

} // namespace

bool SmartPointerAnalyzer::isObjectClass(const std::string& type) const {
    return classNames.count(type) > 0 && !isValueTypeClass(type);
}

bool SmartPointerAnalyzer::shareVariable(const std::string& key, const std::string& reason) {
    auto decision = pointerDecisions.find(key);
    // A weak field stays weak (reading it locks it, which yields a shared handle), and an explicit hint always wins.
    if (decision == pointerDecisions.end() || decision->second != PointerType::UNIQUE) return false;
    auto ref = variableReferences.find(key);
    if (ref != variableReferences.end() && ref->second.hasExplicitHint) return false;
    decision->second = PointerType::SHARED;
    pointerReasons[key] = reason;
    if (ref != variableReferences.end()) ref->second.reason = reason;
    return true;
}

bool SmartPointerAnalyzer::shareCopiedHandles(const Program& program) {
    const ProgramIndex index(program);
    bool changed = false;

    // `returnKeys`: the names this body's return kind is recorded under in methodReturnKinds_ (none for main and constructors).
    auto scanBody = [&](const std::vector<StatementPtr>& body, const Params& params, const std::string& ownClass, const std::string& scope, bool external,
                        const std::vector<std::string>& returnKeys) {
        BodyTypes types{index, ownClass, {}};
        for (const auto& [type, name] : params) types.locals[name] = type;
        auto walk = [&](const astwalk::NodeFn& fn) {
            for (const auto& stmt : body) astwalk::walkStatement(const_cast<Statement*>(stmt.get()), fn);
        };
        walk([&](ASTNode& node) {
            if (auto decl = dynamic_cast<VariableDeclaration*>(&node)) types.locals[decl->identifier] = decl->type;
            else if (auto container = dynamic_cast<ContainerDeclaration*>(&node)) types.locals[container->identifier] = container->type;
            else if (auto loop = dynamic_cast<ForStatement*>(&node)) types.locals[loop->loopVarName] = loop->loopVarType;
        });

        auto shareElements = [&](const Expression* container) {
            if (!isObjectClass(vectorElementType(types.typeOf(container)))) return;
            const std::string name = containerName(container);
            if (name.empty() || containerElementIsShared(name)) return;
            containerElementShared_[name] = true;
            changed = true;
        };
        // `from`, a vector of objects, becomes (or is copied to) the container `to`: one C++ type, so one element kind.
        auto sameElements = [&](const Expression* from, const std::string& to) {
            const std::string name = containerName(from);
            if (name.empty() || to.empty() || !isObjectClass(vectorElementType(types.typeOf(from)))) return;
            if (containerElementIsShared(name) == containerElementIsShared(to)) return;
            containerElementShared_[name] = containerElementShared_[to] = true;
            changed = true;
        };
        // `e` is copied to a second owner. True if that owner receives a shared handle, making the source shared when it has to be. A unique local is shared only
        // when `localIsCopied`: elsewhere it is moved, and the checker treats it as gone.
        auto handsOverShared = [&](const Expression* e, bool localIsCopied) {
            if (!isObjectClass(types.typeOf(e))) return false;
            if (dynamic_cast<const ThisExpression*>(e) != nullptr) return true;
            std::string name;
            const std::string owner = types.fieldOwner(e, name);
            if (!owner.empty()) {
                changed |= shareVariable(buildKey(owner, types.fieldType(owner, name), name), "copied out of the field, so the field and the copy are both owners");
                return true;
            }
            if (auto sub = dynamic_cast<const SubscriptExpression*>(e)) {
                shareElements(sub->object.get());
                return true;
            }
            if (auto id = dynamic_cast<const Identifier*>(e)) {
                const std::string key = buildKey(scope, types.typeOf(e), id->name);
                if (localIsCopied) changed |= shareVariable(key, "copied to a second owner and still usable afterwards");
                auto decision = pointerDecisions.find(key);
                return decision != pointerDecisions.end() && decision->second == PointerType::SHARED;
            }
            return localComesFromSharedCall(e, ownClass, scope);
        };
        auto passArguments = [&](const std::vector<ExpressionPtr>& args, const std::vector<Callee>& callees, bool localIsCopied) {
            for (const Callee& callee : callees) {
                if (callee.params->size() != args.size()) continue;
                for (size_t i = 0; i < args.size(); ++i) {
                    const auto& [paramType, paramName] = (*callee.params)[i];
                    if (isVectorType(paramType)) sameElements(args[i].get(), paramName);
                    if (!isObjectClass(paramType) || !handsOverShared(args[i].get(), localIsCopied)) continue;
                    if (!shareVariable(buildKey(callee.scope, paramType, paramName), "receives a handle its caller keeps")) continue;
                    changed = true;
                    if (!external) sharedParams_.insert(callee.scope + "." + paramName);
                }
            }
        };

        // `Node x = h.cur;` / `x = h.cur;`: a local that receives a shared handle. (A call result is promoteLocalsAssignedFromSharedCalls' job.)
        auto copyToLocal = [&](const std::string& name, const Expression* from) {
            auto type = types.locals.find(name);
            if (type == types.locals.end() || !isObjectClass(type->second) || dynamic_cast<const FunctionCall*>(from) != nullptr) return;
            if (handsOverShared(from, false)) changed |= shareVariable(buildKey(scope, type->second, name), "receives a handle that has another owner");
        };

        walk([&](ASTNode& node) {
            if (auto call = dynamic_cast<FunctionCall*>(&node)) {
                passArguments(call->arguments, types.calleesOf(*call), false);
                // `items.push_back(h.cur);`: the element is a second owner of what the field holds.
                auto member = dynamic_cast<const MemberAccess*>(call->callee.get());
                std::string name;
                if (member != nullptr && member->member == "push_back" && call->arguments.size() == 1 &&
                    isObjectClass(vectorElementType(types.typeOf(member->object.get()))) && !types.fieldOwner(call->arguments[0].get(), name).empty() &&
                    handsOverShared(call->arguments[0].get(), false)) {
                    shareElements(member->object.get());
                }
            } else if (auto neww = dynamic_cast<NewExpression*>(&node)) {
                auto cls = index.classes.find(neww->className);
                if (cls != index.classes.end()) passArguments(neww->arguments, cls->second.constructors, true);
            } else if (auto assign = dynamic_cast<AssignmentStatement*>(&node)) {
                // `items[i] = x;` links like a field store: `x` stays usable, so the element and `x` are both owners.
                sameElements(assign->expression.get(), assign->target == nullptr ? assign->variable : containerName(assign->target.get()));
                if (assign->target == nullptr) copyToLocal(assign->variable, assign->expression.get());
                auto target = dynamic_cast<const SubscriptExpression*>(assign->target.get());
                if (target != nullptr && isObjectClass(types.typeOf(target)) && handsOverShared(assign->expression.get(), true)) {
                    shareElements(target->object.get());
                }
            } else if (auto decl = dynamic_cast<VariableDeclaration*>(&node)) {
                sameElements(decl->expression.get(), decl->identifier);
                if (!decl->isObserver) copyToLocal(decl->identifier, decl->expression.get());
            } else if (auto ret = dynamic_cast<ReturnStatement*>(&node)) {
                // `return items[i];` / `return h.cur;`: the caller becomes a second owner.
                std::string name;
                const Expression* value = ret->expression.get();
                if (returnKeys.empty() || (dynamic_cast<const SubscriptExpression*>(value) == nullptr && types.fieldOwner(value, name).empty())) return;
                if (!handsOverShared(value, false)) return;
                for (const std::string& key : returnKeys) changed |= methodReturnKinds_.emplace(key, PointerType::SHARED).second;
            }
        });
    };

    for (const auto& stmt : program.statements) {
        const bool external = stmt->isExternalDeclaration;
        if (auto fn = dynamic_cast<const FunctionDeclaration*>(stmt.get())) {
            std::vector<std::string> keys{makeMemberKey("", fn->name)};
            if (!fn->namespaceName.empty()) keys.push_back(makeMemberKey("", fn->namespaceName + "::" + fn->name));
            scanBody(fn->body, fn->parameters, "", fn->name, external, keys);
        } else if (auto mn = dynamic_cast<const MainFunction*>(stmt.get())) {
            scanBody(mn->body, {}, "", "main", external, {});
        } else if (auto cls = dynamic_cast<const ClassDeclaration*>(stmt.get())) {
            for (const auto& member : cls->members) {
                if (auto method = dynamic_cast<const MethodDeclaration*>(member.get())) {
                    std::vector<std::string> keys;
                    if (method->specializationArg.empty()) keys.push_back(makeMemberKey(cls->name, method->name));
                    if (!keys.empty() && !cls->namespaceName.empty()) keys.push_back(makeMemberKey(cls->namespaceName + "::" + cls->name, method->name));
                    scanBody(method->body, method->parameters, cls->name, cls->name + "::" + method->name, external, keys);
                } else if (auto ctor = dynamic_cast<const ConstructorDeclaration*>(member.get())) {
                    scanBody(ctor->body, ctor->parameters, cls->name, cls->name + "::" + ctor->name, external, {});
                }
            }
        }
    }
    return changed;
}

} // namespace cling
