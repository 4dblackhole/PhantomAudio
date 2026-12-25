"""코드 구조 원칙(Rust식 소유권, 트리 참조, 정상 실행 예외 금지 등)을 어긴 자리를 기계적으로 찾고, 하나라도 있으면
실패합니다. PhantomCore와 YOUMU가 같은 파일을 쓰고, 저장소마다 `style-config.json`이 범위를 정합니다.

사용(저장소 어디서든):
    python Scripts/Verify/check_style.py                 # 검사(기본). 위반이 있으면 종료 코드 1
    python Scripts/Verify/check_style.py --changed       # origin/main과 다른 파일만 검사(PR 전 대상 검사)
    python Scripts/Verify/check_style.py --files a.cpp b.h
    python Scripts/Verify/check_style.py --list [규칙]   # 지금 잡히는 자리를 모두 보여 줌
    python Scripts/Verify/check_style.py --self-test     # 규칙마다 일부러 넣은 위반이 잡히는지 확인

규칙(이름: 무엇을 셈):
    singleton-instance   `static ... Instance(` 접근자
    static-local         함수 안의 가변 `static` 객체(const·constexpr 아님)
    global-mutable       namespace 범위의 가변 변수, 클래스의 가변 `static` 데이터 멤버
    shared-ptr-reason    `shared_ptr`를 담는 클래스 멤버·namespace 변수인데 그 선언이나 바로 윗줄에 주석이 없음
    raw-pointer-member   클래스의 raw pointer 데이터 멤버(멤버 포인터 `T C::*` 제외)인데 그 선언이나 바로 윗줄에 주석이 없음
    raw-new              `new` 식(`operator new` 선언 제외)
    release              `.release()`로 소유를 놓음
    throw                `throw`
    catch                `catch (`
    mutable              클래스의 `mutable` 데이터 멤버(람다 `mutable` 제외)
    const-cast           `const_cast<`
    bool-out-error       bool을 돌려주며 const가 아닌 `std::string&`/`std::wstring&` 인자를 받는 함수
    sentinel-default     클래스 멤버의 `{-1}` / `= -1` 기본값
    enum-switch          `switch (` (enum인지는 가리지 않음)

엄격: `style-config.json`의 "strict"에 든 규칙은 주석이 있어도 셉니다(예: raw-pointer-member를 엄격하게 두면 멤버로 남는
빌림은 `Borrowed<T>`로 두고, 빌림이 아닌 포인터만 style-allow로 이유를 답니다).

허용: 위반 줄이나 바로 윗줄에 `style-allow(규칙): 이유` 주석을 달면 그 자리는 세지 않습니다. 폴더·파일 단위 예외는
`style-config.json`의 "allow"에 이유와 함께 둡니다. 정확한 문법 분석이 아니라서 못 잡는 것은 Verification.md에 적었습니다.

허용 조건: "allow-reasons"에 든 규칙은 이유가 정해 둔 낱말(예: enum-switch의 `closed,`)로 시작할 때만, "allow-only"에 든
규칙은 그 경로의 파일에서만 style-allow를 받습니다. 그 밖의 style-allow는 없는 것으로 칩니다.
"""
import fnmatch, json, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))
CONFIG_PATH = os.path.join(HERE, 'style-config.json')
EXTENSIONS = ('.cpp', '.h', '.hpp', '.inl')
RULES = ('singleton-instance', 'static-local', 'global-mutable', 'shared-ptr-reason', 'raw-pointer-member',
         'raw-new', 'release', 'throw', 'catch', 'mutable', 'const-cast', 'bool-out-error', 'sentinel-default',
         'enum-switch')


def strip(code):
    """Blanks comments, string and character literals and preprocessor lines; keeps every newline."""
    out, i, n = [], 0, len(code)
    while i < n:
        c = code[i]
        if code.startswith('//', i):
            j = code.find('\n', i)
            i = n if j < 0 else j
        elif code.startswith('/*', i):
            j = code.find('*/', i + 2)
            seg = code[i:(n if j < 0 else j + 2)]
            out.append('\n' * seg.count('\n'))
            i = n if j < 0 else j + 2
        elif c == 'R' and code.startswith('R"', i) and not (i > 0 and (code[i - 1].isalnum() or code[i - 1] == '_')):
            m = re.match(r'R"([^()\\ ]{0,16})\(', code[i:])
            if not m:
                out.append(c); i += 1; continue
            end = code.find(')' + m.group(1) + '"', i)
            seg = code[i:(n if end < 0 else end + len(m.group(1)) + 2)]
            out.append('""' + '\n' * seg.count('\n'))
            i += len(seg)
        elif c == '\'' and i > 0 and code[i - 1].isalnum() and i + 1 < n and code[i + 1].isalnum() \
                and not re.search(r'(\bu8|\b[uUL])$', code[max(0, i - 2):i]):
            out.append(c); i += 1  # digit separator such as 240'000
        elif c in '"\'':
            j = i + 1
            while j < n and code[j] != c and code[j] != '\n':
                j += 2 if code[j] == '\\' else 1
            out.append(c + c)
            i = j + 1
        elif c == '#' and (i == 0 or code[i - 1] == '\n' or code[code.rfind('\n', 0, i) + 1:i].strip() == ''):
            j = i
            while True:  # a directive continues over backslash-newlines
                k = code.find('\n', j)
                if k < 0:
                    k = n
                    break
                if code[k - 1] != '\\':
                    break
                out.append('\n')
                j = k + 1
            i = k
        else:
            out.append(c); i += 1
    return ''.join(out)


TOKEN_RULES = (
    ('singleton-instance', re.compile(r'\bstatic\b[^;{}()]*\bInstance\s*\(')),
    ('raw-new', re.compile(r'(?<!operator )(?<!operator)\bnew\b(?!\s*\[\]\s*\()(?=\s*[\w:(])')),
    ('release', re.compile(r'\.\s*release\s*\(\s*\)')),
    ('throw', re.compile(r'\bthrow\b')),
    ('catch', re.compile(r'\bcatch\s*\(')),
    ('const-cast', re.compile(r'\bconst_cast\s*<')),
    ('enum-switch', re.compile(r'\bswitch\s*\(')),
)
SHARED_PTR = re.compile(r'\bshared_ptr\s*<')
BOOL_FUNCTION = re.compile(r'\bbool\s+[\w:~]+\s*\(')
OUT_STRING = re.compile(r'(^|[,(])\s*std::w?string\s*&(?!&)')
DECL_SKIP = re.compile(r'^(using|typedef|template|friend|static_assert|extern|namespace|class|struct|enum|union|'
                       r'return|concept|requires|goto|case|default)\b')
ACCESS = re.compile(r'^\s*(public|private|protected)\s*:')
ATTRIBUTE = re.compile(r'\[\[[^\]]*\]\]')
CONST_SPEC = re.compile(r'\b(constexpr|consteval|constinit)\b|^\s*(\w+\s+)*const\b')
VARIABLE = re.compile(r'^[\w:<>,\s\*&]+?[\s\*&>]\w+\s*(\[[^\]]*\])?\s*(=.*|\{.*\})?$', re.S)
POINTER_MEMBER = re.compile(r'\*\s*(const\s+)?\w+\s*(\{[^}]*\}|=[^;]*)?$', re.S)
MEMBER_POINTER = re.compile(r'::\s*\*\s*(const\s+)?\w+\s*(\{[^}]*\}|=[^;]*)?$', re.S)  # T C::*name: no object
SENTINEL = re.compile(r'(\{\s*-\s*1(\.0*)?[fF]?\s*\}|=\s*-\s*1(\.0*)?[fF]?)\s*$')
FUNCTION_HEADER = re.compile(r'\)\s*((const|noexcept|override|final|mutable|volatile|&|&&)\s*|noexcept\s*\([^)]*\)\s*'
                             r'|->[^{;]*|requires[^{;]*)*$', re.S)


def classify(header, top):
    """Kind of scope a `{` opens, from the text since the previous ; { or }."""
    if re.search(r'\bnamespace\b', header) or re.search(r'\bextern\s*""\s*$', header):
        return 'ns'
    if re.search(r'\benum\b', header):
        return 'enum'
    if top in ('func', 'block'):
        return 'block'
    if FUNCTION_HEADER.search(header.strip()):
        return 'func'
    if re.search(r'\b(class|struct|union)\b', header) and '=' not in header:
        return 'class'
    return 'init'


def line_of(code, position):
    return code.count('\n', 0, position) + 1


def has_comment(original_lines, first, last):
    """A reason comment on the declaration's lines or on the line just above them."""
    for number in range(max(1, first - 1), last + 1):
        text = original_lines[number - 1] if number - 1 < len(original_lines) else ''
        if '//' in text or '/*' in text:
            return True
    return False


def accept_any(rule, reason):
    return True


def allowed(original_lines, number, rule, accepts=accept_any):
    """A `style-allow(rule): reason` on the line or the line above whose reason `accepts` takes."""
    marker = f'style-allow({rule})'
    for candidate in (number, number - 1):
        if 1 <= candidate <= len(original_lines):
            text = original_lines[candidate - 1]
            if marker in text:
                reason = text.split(marker, 1)[1].lstrip(':').strip()
                if accepts(rule, reason):
                    return True
    return False


def inline_policy(rel, config):
    """Which style-allow reasons count for the file `rel`: "allow-reasons" asks the reason to start with one of its
    words, "allow-only" takes style-allow only in its paths."""
    reasons = config.get('allow-reasons', {})
    places = config.get('allow-only', {})

    def accepts(rule, reason):
        if rule in places and not any(fnmatch.fnmatch(rel, path) for path in places[rule]):
            return False
        if rule in reasons:
            words = reason.split(maxsplit=1)
            return bool(words) and words[0].rstrip(',:;.') in reasons[rule]
        return True
    return accepts


def statement_hits(code, start, end, scope, original_lines, strict=frozenset()):
    text = code[start:end]
    body = ATTRIBUTE.sub(' ', ACCESS.sub(' ', text)).strip()
    if not body or DECL_SKIP.match(body):
        return []
    lead = len(text) - len(text.lstrip())
    first = line_of(code, start + lead)
    last = line_of(code, end)
    hits = []
    head = re.split(r'[={]', body, maxsplit=1)[0]
    is_static = re.match(r'^(inline\s+|thread_local\s+)*static\b', body) is not None
    constant = CONST_SPEC.search(head) is not None
    def unexplained(rule):
        return rule in strict or not has_comment(original_lines, first, last)

    if scope in ('class', 'ns') and SHARED_PTR.search(head) and '(' not in head:
        if unexplained('shared-ptr-reason'):
            hits.append(('shared-ptr-reason', last))
    if scope == 'class':
        if '(' in head:
            return hits
        if is_static:
            if not constant:
                hits.append(('global-mutable', last))
            return hits
        if re.search(r'\bmutable\b', head):
            hits.append(('mutable', last))
        pointer = POINTER_MEMBER.search(body) is not None and MEMBER_POINTER.search(body) is None
        if pointer and unexplained('raw-pointer-member'):
            hits.append(('raw-pointer-member', last))
        if SENTINEL.search(body):
            hits.append(('sentinel-default', last))
    elif scope == 'ns':
        if '(' in head or constant or not VARIABLE.match(body):
            return hits
        hits.append(('global-mutable', last))
    elif scope in ('func', 'block'):
        if is_static and not constant and '(' not in head.replace('static', ''):
            hits.append(('static-local', last))
    return hits


def scan(raw, strict=frozenset(), accepts=accept_any):
    """(rule, line) for every place the rules find in one file's text; strict rules count even with a comment, and a
    style-allow counts only if `accepts` takes its reason."""
    original_lines = raw.split('\n')
    code = strip(raw)
    hits = []
    for rule, pattern in TOKEN_RULES:
        for m in pattern.finditer(code):
            hits.append((rule, line_of(code, m.start())))
    for m in BOOL_FUNCTION.finditer(code):
        depth, j = 1, m.end()
        while j < len(code) and depth:
            depth += {'(': 1, ')': -1}.get(code[j], 0)
            j += 1
        if OUT_STRING.search('(' + code[m.end():j - 1]):
            hits.append(('bool-out-error', line_of(code, m.start())))
    stack, start = [], 0
    for i, c in enumerate(code):
        if c == '{':
            kind = classify(code[start:i], stack[-1] if stack else 'ns')
            stack.append(kind)
            if kind != 'init':  # a braced initializer stays part of its declaration
                start = i + 1
        elif c == '}':
            closed = stack.pop() if stack else 'ns'
            if closed != 'init':
                start = i + 1
        elif c == ';':
            scope = stack[-1] if stack else 'ns'
            if scope != 'init':
                hits.extend(statement_hits(code, start, i, scope, original_lines, strict))
            start = i + 1
    # Token rules and statement rules have different names, so no place is counted twice.
    result = [h for h in sorted(hits, key=lambda h: (h[1], h[0])) if not allowed(original_lines, h[1], h[0], accepts)]
    return result


def load_json(path, default):
    if not os.path.exists(path):
        return default
    with open(path, encoding='utf-8') as stream:
        return json.load(stream)


def relative(path):
    return os.path.relpath(path, REPO_ROOT).replace('\\', '/')


def is_skipped(rel, config):
    padded = '/' + rel
    return any(part in padded for part in config.get('skip', []))


def allowed_by_config(rel, rule, config):
    for entry in config.get('allow', []):
        if fnmatch.fnmatch(rel, entry['path']) and rule in entry['rules']:
            return True
    return False


def source_files(config):
    for root_dir in config['dirs']:
        for folder, _, names in os.walk(os.path.join(REPO_ROOT, root_dir)):
            for name in names:
                if name.endswith(EXTENSIONS):
                    rel = relative(os.path.join(folder, name))
                    if not is_skipped(rel, config):
                        yield rel


def changed_files(config, base):
    names = subprocess.run(['git', 'diff', '--name-only', f'{base}...HEAD'], cwd=REPO_ROOT, capture_output=True,
                           text=True, check=True).stdout.split()
    names += subprocess.run(['git', 'diff', '--name-only', 'HEAD'], cwd=REPO_ROOT, capture_output=True, text=True,
                            check=True).stdout.split()
    names += subprocess.run(['git', 'ls-files', '--others', '--exclude-standard'], cwd=REPO_ROOT, capture_output=True,
                            text=True, check=True).stdout.split()
    roots = tuple(d.rstrip('/') + '/' for d in config['dirs'])
    for rel in sorted(set(names)):
        if rel.endswith(EXTENSIONS) and rel.startswith(roots) and not is_skipped(rel, config):
            if os.path.exists(os.path.join(REPO_ROOT, rel)):
                yield rel


def file_hits(rel, config):
    with open(os.path.join(REPO_ROOT, rel), encoding='utf-8-sig', errors='replace') as stream:
        found = scan(stream.read(), frozenset(config.get('strict', [])), inline_policy(rel, config))
    return [h for h in found if not allowed_by_config(rel, h[0], config)]


def violations(files, config):
    """`path:line: rule` for every place the rules find in files."""
    found = []
    for rel in files:
        found += [(rel, number, rule) for rule, number in file_hits(rel, config)]
    return found


SELF_TEST = {
    'singleton-instance': ('class A { public: static A &Instance(); };', 1),
    'static-local': ('int F() { static int calls = 0; return ++calls; }', 1),
    'global-mutable': ('namespace n { int counter = 0; }\nclass B { static int shared; };', 2),
    'shared-ptr-reason': ('std::shared_ptr<int> value;', 1),
    'raw-pointer-member': ('class C { int *borrowed_{}; };', 1),
    'raw-new': ('auto p = std::unique_ptr<int>(new int(1));', 1),
    'release': ('int *Take(std::unique_ptr<int> p) { return p.release(); }', 1),
    'throw': ('void G() { throw 1; }', 1),
    'catch': ('void H() { try { G(); } catch (...) {} }', 1),
    'mutable': ('class D { mutable int cache_{}; };', 1),
    'const-cast': ('int *I(const int *p) { return const_cast<int *>(p); }', 1),
    'bool-out-error': ('bool Load(const char *path, std::string &error);', 1),
    'sentinel-default': ('struct E { int index{-1}; double age = -1.0; };', 2),
    'enum-switch': ('int J(int k) { switch (k) { default: return 0; } }', 1),
}
SELF_TEST_CLEAN = '''
class F
{
    // Shared with the loader thread, which keeps it alive until it finishes.
    std::shared_ptr<int> shared_;
    // Borrowed from the session, which outlives this view.
    const int *borrowed_{};
    static constexpr int Limit = 4;
    static const int Other;
    int value_{1};
    std::vector<int *> pointers_;
    int Holder::*member_{};
    void Run() const { auto f = [count = 0]() mutable { return ++count; }; static constexpr int K = 2; }
};
namespace g { constexpr int Size = 3; const char *const Name = "x"; void Declare(int value); }
void *operator new(std::size_t size);
bool Check(const std::string &text);
int Throwing() { throw 1; } // style-allow(throw): a real error the test needs.
'''


def self_test():
    failures = []
    for rule, (snippet, expected) in SELF_TEST.items():
        found = [h for h in scan(snippet) if h[0] == rule]
        if len(found) != expected:
            failures.append(f'{rule}: 위반 {expected}개를 넣었는데 {len(found)}개를 잡음 ({snippet!r})')
    clean = scan(SELF_TEST_CLEAN)
    if clean:
        failures.append(f'규칙에 맞는 코드에서 {len(clean)}개를 잡음: {clean}')
    # Strict: a comment no longer explains a raw pointer member; style-allow and pointers to members still pass.
    strict_snippet = ('class K\n{\n    // Borrowed from the session.\n    const int *borrowed_{};\n'
                      '    const char *key_{}; // style-allow(raw-pointer-member): static table\n'
                      '    int Holder::*member_{};\n};\n')
    strict_hits = scan(strict_snippet, frozenset({'raw-pointer-member'}))
    if [h[0] for h in strict_hits] != ['raw-pointer-member'] or scan(strict_snippet):
        failures.append(f'strict raw-pointer-member: 엄격 {strict_hits}, 기본 {scan(strict_snippet)}')
    # Allow conditions: a reason word for enum-switch and mutable, a path for global-mutable.
    policy = {'allow-reasons': {'enum-switch': ['closed'], 'mutable': ['counter', 'lazy']},
              'allow-only': {'global-mutable': ['Watch/*']}}
    conditioned = ('int J(int k)\n{\n    switch (k) // style-allow(enum-switch): closed, three states\n    { default: return 0; }\n'
                   '    switch (k) // style-allow(enum-switch): the one place\n    { default: return 1; }\n}\n'
                   'namespace n\n{\n    // style-allow(global-mutable): the one log.\n    int log = 0;\n}\n'
                   'class C\n{\n    // style-allow(mutable): lazy, rebuilt by a const get\n    mutable int world_{};\n'
                   '    // style-allow(mutable): a lock for a const getter\n    mutable int lock_{};\n};\n')
    inside = scan(conditioned, accepts=inline_policy('Watch/Log.cpp', policy))
    outside = scan(conditioned, accepts=inline_policy('Other/Log.cpp', policy))
    if inside != [('enum-switch', 5), ('mutable', 18)] or outside != [('enum-switch', 5), ('global-mutable', 11), ('mutable', 18)]:
        failures.append(f'allow conditions: 감시 모듈 안 {inside}, 밖 {outside}')
    for message in failures:
        print('SELF-TEST FAIL', message)
    if failures:
        return 1
    print(f'style self-test passed: {len(SELF_TEST)} rules catch their violation, clean code has none.')
    return 0


def main(argv):
    try:  # a console without Korean glyphs must not stop the check
        sys.stdout.reconfigure(errors='replace')
    except AttributeError:
        pass
    if '--self-test' in argv:
        return self_test()
    config = load_json(CONFIG_PATH, None)
    if config is None:
        print(f'style-config.json이 없습니다: {CONFIG_PATH}')
        return 2
    listing = '--list' in argv
    only_rule = None
    if listing:
        index = argv.index('--list')
        if index + 1 < len(argv) and argv[index + 1] in RULES:
            only_rule = argv[index + 1]
    if '--files' in argv:
        files = [relative(os.path.abspath(p)) for p in argv[argv.index('--files') + 1:] if not p.startswith('--')]
    elif '--changed' in argv:
        index = argv.index('--changed')
        base = argv[index + 1] if index + 1 < len(argv) and not argv[index + 1].startswith('--') else 'origin/main'
        files = list(changed_files(config, base))
    else:
        files = sorted(source_files(config))
    found = violations(files, config)
    if listing:
        for rel, number, rule in found:
            if only_rule in (None, rule):
                print(f'{rel}:{number}: {rule}')
    else:
        for rel, number, rule in found:
            print(f'STYLE FAIL {rel}:{number}: {rule}')
    print(f'style: 파일 {len(files)}개 검사, 위반 {len(found)}개.')
    if found:
        print('위반은 고칩니다. 고칠 수 없는 자리만 그 줄에 `// style-allow(규칙): 이유`를 답니다.')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
