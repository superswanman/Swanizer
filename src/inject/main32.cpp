// 32bitの対象に注入するための補助。swanize.exeからだけ使う。
#include "inject/inject.h"

#include <cstdlib>

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    const std::wstring error =
        swan::Inject(wcstoul(argv[1], nullptr, 10), wcstoul(argv[2], nullptr, 10));
    if (error.empty()) return 0;
    fprintf(stderr, "swaninject32: %s\n", swan::ToUtf8(error).c_str());
    return 1;
}
