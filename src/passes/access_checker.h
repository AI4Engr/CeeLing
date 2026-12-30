#pragma once

#include <string>
#include <vector>

#include "syntax/ast.h"

namespace cling {

struct AccessError {
    std::string file;      // the file the offending code is in ("" = the file being compiled)
    int line = 0;
    int column = 0;
    std::string message;
    std::string help;
};

// `private:` and `protected:` as in C++: a private member is reachable from its own class only, a protected one also from derived classes (through an object of the
// derived class). The same labels are written to the generated C++, so g++ would refuse the same programs; checking here gives the .clg line and the reason.
//
// Runs before desugarClosures: a closure written inside a method has the access of the class around it, like a C++ lambda (the emitter makes the closure's class a
// friend). An expression whose type is not known here is left to g++.
std::vector<AccessError> checkAccess(const Program& program);

}  // namespace cling
