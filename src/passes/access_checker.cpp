#include "passes/access_checker.h"

#include <map>
#include <set>

#include "facts/library_summary.h"

namespace cling {

namespace {

const char* nameOf(Access access) {
    return access == Access::Private ? "private" : access == Access::Protected ? "protected" : "public";
}

class Checker {
public:
    explicit Checker(const Program& program) : program_(program) {
        for (const auto& stmt : program.statements) {
            if (auto cls = dynamic_cast<const ClassDeclaration*>(stmt.get())) {
                classes_[cls->name] = cls;
                if (!cls->namespaceName.empty()) classes_[cls->namespaceName + "::" + cls->name] = cls;
            } else if (auto fn = dynamic_cast<const FunctionDeclaration*>(stmt.get())) {
                functionReturns_[fn->name] = fn->returnType;
                if (!fn->namespaceName.empty()) functionReturns_[fn->namespaceName + "::" + fn->name] = fn->returnType;
            }
        }
    }

    std::vector<AccessError> run() {
        for (const auto& stmt : program_.statements) {
            file_ = stmt->isExternalDeclaration ? stmt->originFile : "";
            self_ = nullptr;
            if (auto fn = dynamic_cast<const FunctionDeclaration*>(stmt.get())) {
                body(fn->body, fn->parameters);
            } else if (auto mn = dynamic_cast<const MainFunction*>(stmt.get())) {
                body(mn->body, {});
            } else if (auto cls = dynamic_cast<const ClassDeclaration*>(stmt.get())) {
                self_ = cls;
                for (const auto& member : cls->members) {
                    if (auto method = dynamic_cast<const MethodDeclaration*>(member.get())) {
                        if (method->access != Access::Public && method->name.rfind("operator", 0) == 0) {
                            report(*method, "`" + cls->name + "::" + method->name + "` is " + nameOf(method->access),
                                   "an operator must be public: it is used by writing the operator (or a range-for), not by calling it by name");
                        }
                        body(method->body, method->parameters);
                    } else if (auto ctor = dynamic_cast<const ConstructorDeclaration*>(member.get())) {
                        if (ctor->access == Access::Private) {
                            report(*ctor, "the constructor of `" + cls->name + "` is private",
                                   "members before the first label of a `class` are private: write `public:` above the constructor. (`protected:` makes a class that only derived classes "
                                   "can construct; a private constructor is not supported, because objects are created by std::make_unique / std::make_shared.)");
                        }
                        body(ctor->body, ctor->parameters);
                    }
                }
            }
        }
        return std::move(errors_);
    }

private:
    using Params = std::vector<std::pair<std::string, std::string>>;

    void report(const ASTNode& at, const std::string& message, const std::string& help) {
        errors_.push_back({file_, at.loc.line, at.loc.column, message, help});
    }

    const ClassDeclaration* classNamed(const std::string& name) const {
        auto it = classes_.find(name);
        return it == classes_.end() ? nullptr : it->second;
    }
    const ClassDeclaration* baseOf(const ClassDeclaration* cls) const { return cls->baseClass.empty() ? nullptr : classNamed(cls->baseClass); }

    bool derivesFrom(const ClassDeclaration* cls, const ClassDeclaration* ancestor) const {
        for (; cls != nullptr; cls = baseOf(cls)) {
            if (cls == ancestor) return true;
        }
        return false;
    }

    // The field `name` as seen from `cls` (its own, else the nearest base's); `owner` is the class that declares it.
    const Statement* findField(const ClassDeclaration* cls, const std::string& name, const ClassDeclaration*& owner, std::string& type) const {
        for (; cls != nullptr; cls = baseOf(cls)) {
            for (const auto& member : cls->members) {
                if (auto field = dynamic_cast<const VariableDeclaration*>(member.get()); field != nullptr && field->identifier == name) {
                    owner = cls;
                    type = field->type;
                    return field;
                }
                if (auto field = dynamic_cast<const ContainerDeclaration*>(member.get()); field != nullptr && field->identifier == name) {
                    owner = cls;
                    type = field->type;
                    return field;
                }
            }
        }
        return nullptr;
    }

    // The method a call names: the nearest class that declares the name, and there the most accessible overload taking `arity` arguments. A specialization has the
    // access of its primary, which is a member too.
    const MethodDeclaration* findMethod(const ClassDeclaration* cls, const std::string& name, size_t arity, const ClassDeclaration*& owner) const {
        for (; cls != nullptr; cls = baseOf(cls)) {
            const MethodDeclaration* best = nullptr;
            bool bestFits = false;
            for (const auto& member : cls->members) {
                auto method = dynamic_cast<const MethodDeclaration*>(member.get());
                if (method == nullptr || method->name != name || !method->specializationArg.empty()) continue;
                const bool fits = method->parameters.size() == arity;
                if (best == nullptr || (fits && !bestFits) || (fits == bestFits && method->access < best->access)) {
                    best = method;
                    bestFits = fits;
                }
            }
            if (best != nullptr) {
                owner = cls;
                return best;
            }
        }
        return nullptr;
    }

    // `receiver` is the static class of the object, or nullptr for the current object.
    void require(const ASTNode& at, Access access, const ClassDeclaration* owner, const ClassDeclaration* receiver, const std::string& member) {
        if (access == Access::Public || self_ == owner) return;
        const bool derived = self_ != nullptr && derivesFrom(self_, owner);
        if (access == Access::Protected && derived && (receiver == nullptr || derivesFrom(receiver, self_))) return;
        const std::string from = self_ == nullptr ? "from outside the class" : "from class `" + self_->name + "`";
        std::string help;
        if (access == Access::Private) {
            help = "only methods of `" + owner->name + "` can use it: call a public method, or move the member below a `public:` label";
            if (derived) help += " (or `protected:`, for derived classes)";
            if (!owner->isValueType) help += ". Members before the first label of a `class` are private";
        } else {
            help = derived ? "a derived class reaches a protected member of its base through its own objects (`" + self_->name + "`), not through another object of the base"
                           : "only `" + owner->name + "` and classes derived from it can use it";
        }
        report(at, "`" + owner->name + "::" + member + "` is " + nameOf(access) + " and cannot be used " + from, help);
    }

    void requireMethod(const ASTNode& at, const ClassDeclaration* cls, const std::string& name, size_t arity, const ClassDeclaration* receiver) {
        const ClassDeclaration* owner = nullptr;
        if (auto method = findMethod(cls, name, arity, owner)) require(at, method->access, owner, receiver, name);
    }

    // ---- types: enough to know the class of a receiver; "" when not known ----

    bool local(const std::string& name, std::string& type) const {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            auto it = scope->find(name);
            if (it != scope->end()) {
                type = it->second;
                return true;
            }
        }
        return false;
    }

    std::string typeOf(const Expression* e) const {
        std::string type;
        const ClassDeclaration* owner = nullptr;
        if (dynamic_cast<const ThisExpression*>(e) != nullptr) return self_ == nullptr ? "" : self_->name;
        if (auto id = dynamic_cast<const Identifier*>(e)) {
            if (!local(id->name, type)) findField(self_, id->name, owner, type);
        } else if (auto member = dynamic_cast<const MemberAccess*>(e)) {
            findField(classNamed(typeOf(member->object.get())), member->member, owner, type);
        } else if (auto sub = dynamic_cast<const SubscriptExpression*>(e)) {
            const std::string container = typeOf(sub->object.get());
            if (auto method = findMethod(classNamed(container), "operator[]", 1, owner)) type = method->returnType;
            else type = vectorElementType(container);
        } else if (auto un = dynamic_cast<const UnaryExpression*>(e)) {
            if (auto method = findMethod(classNamed(typeOf(un->operand.get())), "operator" + un->operator_str, 0, owner)) type = method->returnType;
        } else if (auto neww = dynamic_cast<const NewExpression*>(e)) {
            type = neww->className;
        } else if (auto call = dynamic_cast<const FunctionCall*>(e)) {
            if (!call->templateArg.empty()) return "";
            if (auto member = dynamic_cast<const MemberAccess*>(call->callee.get())) {
                const std::string receiver = typeOf(member->object.get());
                if (isChannelType(receiver)) return member->member == "take" ? channelElementType(receiver) : "";
                if (auto method = findMethod(classNamed(receiver), member->member, call->arguments.size(), owner)) type = method->returnType;
            } else if (call->callee == nullptr) {
                if (auto method = findMethod(self_, call->function_name, call->arguments.size(), owner)) return method->returnType;
                auto fn = functionReturns_.find(call->function_name);
                if (fn != functionReturns_.end()) type = fn->second;
            }
        }
        return type;
    }

    // ---- the walk ----

    void body(const std::vector<StatementPtr>& statements, const Params& params) {
        scopes_.emplace_back();
        for (const auto& [type, name] : params) scopes_.back()[name] = type;
        block(statements);
        scopes_.pop_back();
    }

    void block(const std::vector<StatementPtr>& statements) {
        scopes_.emplace_back();
        for (const auto& stmt : statements) statement(stmt.get());
        scopes_.pop_back();
    }

    void bareName(const ASTNode& at, const std::string& name) {
        std::string type;
        const ClassDeclaration* owner = nullptr;
        if (local(name, type)) return;
        if (auto field = findField(self_, name, owner, type)) require(at, field->access, owner, nullptr, name);
    }

    void statement(const Statement* stmt) {
        if (auto decl = dynamic_cast<const VariableDeclaration*>(stmt)) {
            expression(decl->expression.get());
            scopes_.back()[decl->identifier] = decl->type;
        } else if (auto container = dynamic_cast<const ContainerDeclaration*>(stmt)) {
            scopes_.back()[container->identifier] = container->type;
        } else if (auto assign = dynamic_cast<const AssignmentStatement*>(stmt)) {
            if (assign->target) expression(assign->target.get());
            else bareName(*assign, assign->variable);
            expression(assign->expression.get());
        } else if (auto expr = dynamic_cast<const ExpressionStatement*>(stmt)) {
            expression(expr->expression.get());
        } else if (auto ret = dynamic_cast<const ReturnStatement*>(stmt)) {
            expression(ret->expression.get());
        } else if (auto thrown = dynamic_cast<const ThrowStatement*>(stmt)) {
            expression(thrown->expression.get());
        } else if (auto ifs = dynamic_cast<const IfStatement*>(stmt)) {
            expression(ifs->condition.get());
            block(ifs->body);
            block(ifs->elseBody);
        } else if (auto whiles = dynamic_cast<const WhileStatement*>(stmt)) {
            expression(whiles->condition.get());
            block(whiles->body);
        } else if (auto fors = dynamic_cast<const ForStatement*>(stmt)) {
            expression(fors->container.get());
            if (auto cls = classNamed(typeOf(fors->container.get()))) {     // the loop calls begin() and end()
                requireMethod(*fors, cls, "begin", 0, cls);
                requireMethod(*fors, cls, "end", 0, cls);
            }
            body(fors->body, {{fors->loopVarType, fors->loopVarName}});
        } else if (auto trys = dynamic_cast<const TryStatement*>(stmt)) {
            block(trys->body);
            body(trys->catchBody, {{"string", trys->catchIdentifier}});
        }
    }

    void expression(const Expression* e) {
        if (e == nullptr) return;
        if (auto id = dynamic_cast<const Identifier*>(e)) {
            bareName(*id, id->name);
        } else if (auto member = dynamic_cast<const MemberAccess*>(e)) {
            expression(member->object.get());
            const ClassDeclaration* cls = classNamed(typeOf(member->object.get()));
            const ClassDeclaration* owner = nullptr;
            std::string type;
            if (auto field = findField(cls, member->member, owner, type)) require(*member, field->access, owner, cls, member->member);
        } else if (auto call = dynamic_cast<const FunctionCall*>(e)) {
            if (auto method = dynamic_cast<const MemberAccess*>(call->callee.get())) {
                expression(method->object.get());
                const ClassDeclaration* cls = classNamed(typeOf(method->object.get()));
                requireMethod(*call, cls, method->member, call->arguments.size(), cls);
            } else if (call->callee != nullptr) {
                expression(call->callee.get());
            } else {
                requireMethod(*call, self_, call->function_name, call->arguments.size(), nullptr);
            }
            for (const auto& arg : call->arguments) expression(arg.get());
        } else if (auto neww = dynamic_cast<const NewExpression*>(e)) {
            construct(*neww);
            for (const auto& arg : neww->arguments) expression(arg.get());
        } else if (auto bin = dynamic_cast<const BinaryExpression*>(e)) {
            expression(bin->left.get());
            expression(bin->right.get());
        } else if (auto un = dynamic_cast<const UnaryExpression*>(e)) {
            expression(un->operand.get());
        } else if (auto sub = dynamic_cast<const SubscriptExpression*>(e)) {
            expression(sub->object.get());
            expression(sub->index.get());
        } else if (auto closure = dynamic_cast<const ClosureExpression*>(e)) {
            for (const auto& name : closure->captures) bareName(*closure, name);
            // The closure's class is emitted at global scope, where a class inside a namespace cannot name it as a friend.
            const ClassDeclaration* around = self_;
            if (self_ != nullptr && !self_->namespaceName.empty()) self_ = nullptr;
            body(closure->body, closure->parameters);
            self_ = around;
        }
    }

    void construct(const NewExpression& neww) {
        const ClassDeclaration* cls = classNamed(neww.className);
        if (cls == nullptr) return;
        const ConstructorDeclaration* match = nullptr;
        for (const auto& member : cls->members) {
            auto ctor = dynamic_cast<const ConstructorDeclaration*>(member.get());
            if (ctor == nullptr || ctor->parameters.size() != neww.arguments.size()) continue;
            if (match == nullptr || ctor->access < match->access) match = ctor;
        }
        if (match != nullptr && match->access == Access::Protected) {
            report(neww, "`new " + cls->name + "(...)`: the constructor of `" + cls->name + "` is protected",
                   "a class with a protected constructor is only a base: create an object of a class derived from it");
        }
    }

    const Program& program_;
    std::map<std::string, const ClassDeclaration*> classes_;
    std::map<std::string, std::string> functionReturns_;
    std::vector<std::map<std::string, std::string>> scopes_;     // name -> declared type, innermost last
    const ClassDeclaration* self_ = nullptr;                     // the class whose code is being walked
    std::string file_;
    std::vector<AccessError> errors_;
};

}  // namespace

std::vector<AccessError> checkAccess(const Program& program) { return Checker(program).run(); }

}  // namespace cling
