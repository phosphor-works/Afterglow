// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "SpirvGuard.h"

#include <cstring>
#include <map>
#include <vector>

namespace AfterglowRender {

namespace {

// The opcodes and storage classes of the SPIR-V specification that the pass
// reads or writes.
enum Op : std::uint32_t {
    OpUndef = 1,
    OpEntryPoint = 15,
    OpTypeVoid = 19,
    OpTypeBool = 20,
    OpTypeInt = 21,
    OpTypeVector = 23,
    OpTypeMatrix = 24,
    OpTypeArray = 28,
    OpTypeRuntimeArray = 29,
    OpTypeStruct = 30,
    OpTypePointer = 32,
    OpTypeLast = 38, ///< OpTypeVoid to OpTypeQueue (38) are the core types
    OpConstant = 43,
    OpFunction = 54,
    OpFunctionEnd = 56,
    OpVariable = 59,
    OpLoad = 61,
    OpStore = 62,
    OpAccessChain = 65,
    OpInBoundsAccessChain = 66,
    OpPtrAccessChain = 67,
    OpArrayLength = 68,
    OpInBoundsPtrAccessChain = 70,
    OpBitcast = 124,
    OpIAdd = 128,
    OpISub = 130,
    OpLogicalOr = 166,
    OpLogicalAnd = 167,
    OpLogicalNot = 168,
    OpSelect = 169,
    OpULessThan = 176,
    OpPhi = 245,
    OpLoopMerge = 246,
    OpLabel = 248,
    OpBranch = 249,
    OpBranchConditional = 250,
    OpReturn = 253,
    OpReturnValue = 254,
    OpUnreachable = 255,
};

constexpr std::uint32_t Magic = 0x07230203;
constexpr std::uint32_t StorageClassPrivate = 6;
constexpr std::uint32_t Version14 = 0x00010400;

using Words = std::vector<std::uint32_t>;

/// One instruction: its words, the first with the count and the opcode.
struct Inst
{
    Words words;
    std::uint32_t op() const
    {
        return words[0] & 0xffffu;
    }
    std::uint32_t operator[](std::size_t i) const
    {
        return words[i];
    }
    std::size_t size() const
    {
        return words.size();
    }
};

Inst make(std::uint32_t op, std::initializer_list<std::uint32_t> operands)
{
    Inst inst;
    inst.words.reserve(operands.size() + 1);
    inst.words.push_back(std::uint32_t(operands.size() + 1) << 16 | op);
    inst.words.insert(inst.words.end(), operands);
    return inst;
}

class Guard
{
public:
    Guard(std::uint32_t limit, QString* error)
        : m_limit(limit)
        , m_error(error)
    {
    }

    std::optional<QByteArray> run(const QByteArray& spirv, SpirvGuardStats* stats);

private:
    bool fail(const QString& message)
    {
        if (m_error && m_error->isEmpty())
            *m_error = QStringLiteral("the guard pass: ") + message;
        return false;
    }
    std::uint32_t newId()
    {
        return m_bound++;
    }
    std::uint32_t typeOf(std::uint32_t id) const
    {
        const auto it = m_typeOf.find(id);
        return it == m_typeOf.end() ? 0 : it->second;
    }
    const Inst* type(std::uint32_t id) const
    {
        const auto it = m_types.find(id);
        return it == m_types.end() ? nullptr : &m_insts[it->second];
    }
    std::optional<std::uint32_t> constant(std::uint32_t id) const
    {
        const auto it = m_constants.find(id);
        return it == m_constants.end() ? std::nullopt : std::optional(it->second);
    }

    std::uint32_t uintType();
    std::uint32_t boolType();
    std::uint32_t constantOf(std::uint32_t type, std::uint32_t value);
    std::uint32_t undefOf(std::uint32_t type);
    std::uint32_t counter();

    bool analyze();
    bool guardLoop(std::size_t merge, std::uint32_t header, Words& out);
    bool clampChain(const Inst& chain, Words& out);
    bool clampIndex(std::uint32_t& index, std::uint32_t bound, std::uint32_t structPointer, std::uint32_t member,
                    Words& out);

    std::uint32_t m_limit;
    QString* m_error;
    std::uint32_t m_version = 0;
    std::uint32_t m_bound = 0;
    std::vector<Inst> m_insts;
    std::size_t m_firstFunction = 0;
    std::map<std::uint32_t, std::size_t> m_types; ///< type id -> instruction
    std::map<std::uint32_t, std::uint32_t> m_typeOf; ///< result id -> its type
    std::map<std::uint32_t, std::uint32_t> m_constants; ///< 32-bit integer constant -> value
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> m_newConstants;
    std::map<std::uint32_t, std::uint32_t> m_undefs; ///< type -> OpUndef
    /// A chain that ends at a runtime array: the block pointer and member.
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> m_runtimeArrays;
    /// Loop merge block -> the headers that branch to it with the new exit.
    std::map<std::uint32_t, std::vector<std::uint32_t>> m_newExits;
    std::uint32_t m_uint = 0, m_bool = 0, m_counter = 0;
    Words m_globals; ///< new types, constants and variables, before the first function
    SpirvGuardStats m_stats;
};

std::uint32_t Guard::uintType()
{
    if (!m_uint) {
        m_uint = newId();
        m_globals.insert(m_globals.end(), {4u << 16 | OpTypeInt, m_uint, 32, 0});
    }
    return m_uint;
}

std::uint32_t Guard::boolType()
{
    if (!m_bool) {
        m_bool = newId();
        m_globals.insert(m_globals.end(), {2u << 16 | OpTypeBool, m_bool});
    }
    return m_bool;
}

std::uint32_t Guard::constantOf(std::uint32_t type, std::uint32_t value)
{
    auto [it, added] = m_newConstants.try_emplace({type, value}, 0);
    if (added) {
        it->second = newId();
        m_globals.insert(m_globals.end(), {4u << 16 | OpConstant, type, it->second, value});
    }
    return it->second;
}

std::uint32_t Guard::undefOf(std::uint32_t type)
{
    auto [it, added] = m_undefs.try_emplace(type, 0);
    if (added) {
        it->second = newId();
        m_globals.insert(m_globals.end(), {3u << 16 | OpUndef, type, it->second});
    }
    return it->second;
}

/// The Private counter of the invocation, at zero when it starts.
std::uint32_t Guard::counter()
{
    if (m_counter)
        return m_counter;
    const std::uint32_t uint = uintType();
    std::uint32_t pointer = 0;
    for (const auto& [id, index] : m_types) {
        const Inst& t = m_insts[index];
        if (t.op() == OpTypePointer && t[2] == StorageClassPrivate && t[3] == uint)
            pointer = id;
    }
    if (!pointer) {
        pointer = newId();
        m_globals.insert(m_globals.end(), {4u << 16 | OpTypePointer, pointer, StorageClassPrivate, uint});
    }
    const std::uint32_t zero = constantOf(uint, 0);
    m_counter = newId();
    m_globals.insert(m_globals.end(), {5u << 16 | OpVariable, pointer, m_counter, StorageClassPrivate, zero});
    return m_counter;
}

/// Reads the types, the constants and the type of each result. An
/// instruction after the types whose first operand is a type has a result
/// type and a result: no other instruction of a valid module takes a type
/// there (names and decorations come before the types).
bool Guard::analyze()
{
    m_firstFunction = m_insts.size();
    for (std::size_t i = 0; i < m_insts.size(); ++i) {
        const Inst& inst = m_insts[i];
        const std::uint32_t op = inst.op();
        if (op == OpFunction && m_firstFunction == m_insts.size())
            m_firstFunction = i;
        if (op >= OpTypeVoid && op <= OpTypeLast && inst.size() >= 2) {
            m_types.emplace(inst[1], i);
            if (op == OpTypeInt && inst.size() == 4 && inst[2] == 32 && inst[3] == 0)
                m_uint = inst[1];
            if (op == OpTypeBool)
                m_bool = inst[1];
            continue;
        }
        if (inst.size() >= 3 && m_types.contains(inst[1])) {
            m_typeOf[inst[2]] = inst[1];
            if (op == OpConstant && inst.size() == 4) {
                const Inst* t = type(inst[1]);
                if (t && t->op() == OpTypeInt && (*t)[2] == 32)
                    m_constants[inst[2]] = inst[3];
            }
        }
    }
    if (m_firstFunction == m_insts.size())
        return fail(QStringLiteral("the module has no function"));
    return true;
}

/// Adds the counter check before the OpLoopMerge at @p merge of the loop
/// that @p header starts, and an exit to the merge block on its branch.
bool Guard::guardLoop(std::size_t merge, std::uint32_t header, Words& out)
{
    const Inst& loopMerge = m_insts[merge];
    if (merge + 1 >= m_insts.size())
        return fail(QStringLiteral("a loop header has no branch"));
    Inst branch = m_insts[merge + 1];
    const std::uint32_t exit = loopMerge[1];
    const std::uint32_t uint = uintType(), boolean = boolType(), count = counter();
    const std::uint32_t value = newId(), next = newId(), within = newId();
    const Inst code[] = {
        make(OpLoad, {uint, value, count}),
        make(OpIAdd, {uint, next, value, constantOf(uint, 1)}),
        make(OpStore, {count, next}),
        make(OpULessThan, {boolean, within, value, constantOf(uint, m_limit)}),
    };
    for (const Inst& inst : code)
        out.insert(out.end(), inst.words.begin(), inst.words.end());
    if (branch.op() == OpBranch) {
        if (branch[1] != exit) {
            branch = make(OpBranchConditional, {within, branch[1], exit});
            m_newExits[exit].push_back(header);
        }
    } else if (branch.op() == OpBranchConditional) {
        // One way already leaves the loop: the condition takes the counter
        // in. A header whose both ways stay in the loop has no exit to join.
        if (branch[3] == exit && branch[2] != exit) {
            const std::uint32_t both = newId();
            const Inst all = make(OpLogicalAnd, {boolean, both, within, branch[1]});
            out.insert(out.end(), all.words.begin(), all.words.end());
            branch.words[1] = both;
        } else if (branch[2] == exit && branch[3] != exit) {
            const std::uint32_t over = newId(), either = newId();
            for (const Inst& inst :
                 {make(OpLogicalNot, {boolean, over, within}), make(OpLogicalOr, {boolean, either, branch[1], over})})
                out.insert(out.end(), inst.words.begin(), inst.words.end());
            branch.words[1] = either;
        } else if (branch[2] != exit) {
            return fail(QStringLiteral("a loop header branches only into its loop"));
        }
    } else {
        return fail(QStringLiteral("a loop header ends in a switch"));
    }
    out.insert(out.end(), loopMerge.words.begin(), loopMerge.words.end());
    out.insert(out.end(), branch.words.begin(), branch.words.end());
    ++m_stats.loops;
    return true;
}

/// Clamps @p index below @p bound, a constant count, or, with @p bound 0, the
/// length of the runtime array @p member of the block at @p structPointer.
bool Guard::clampIndex(std::uint32_t& index, std::uint32_t bound, std::uint32_t structPointer, std::uint32_t member,
                       Words& out)
{
    const std::uint32_t indexType = typeOf(index);
    const Inst* t = type(indexType);
    if (!t || t->op() != OpTypeInt || (*t)[2] != 32)
        return fail(QStringLiteral("an index is not a 32-bit integer"));
    if (bound) {
        const auto value = constant(index);
        if (value && *value < bound)
            return true;
        if (value) {
            index = constantOf(indexType, bound - 1);
            ++m_stats.clamps;
            return true;
        }
    }
    const std::uint32_t uint = uintType(), boolean = boolType();
    std::uint32_t length = 0, last = 0;
    if (bound) {
        length = constantOf(indexType, bound);
        last = constantOf(indexType, bound - 1);
    } else {
        length = newId();
        const std::uint32_t lastUint = newId();
        for (const Inst& inst : {make(OpArrayLength, {uint, length, structPointer, member}),
                                 make(OpISub, {uint, lastUint, length, constantOf(uint, 1)})})
            out.insert(out.end(), inst.words.begin(), inst.words.end());
        last = lastUint;
        if (indexType != uint) {
            last = newId();
            const Inst cast = make(OpBitcast, {indexType, last, lastUint});
            out.insert(out.end(), cast.words.begin(), cast.words.end());
        }
    }
    // As unsigned numbers: a negative index is past the end too.
    const std::uint32_t inside = newId(), clamped = newId();
    for (const Inst& inst : {make(OpULessThan, {boolean, inside, index, length}),
                             make(OpSelect, {indexType, clamped, inside, index, last})})
        out.insert(out.end(), inst.words.begin(), inst.words.end());
    index = clamped;
    ++m_stats.clamps;
    return true;
}

/// Writes @p chain with a clamp on each index into an array, a vector or a
/// matrix.
bool Guard::clampChain(const Inst& chain, Words& out)
{
    Inst result = chain;
    const std::uint32_t base = chain[3];
    const Inst* pointer = type(typeOf(base));
    if (!pointer || pointer->op() != OpTypePointer)
        return fail(QStringLiteral("an access chain has a base that is not a pointer"));
    std::uint32_t current = (*pointer)[3];
    // The block and member of a runtime array that the base points to.
    std::optional<std::pair<std::uint32_t, std::uint32_t>> runtime;
    if (const auto it = m_runtimeArrays.find(base); it != m_runtimeArrays.end())
        runtime = it->second;
    for (std::size_t i = 4; i < chain.size(); ++i) {
        const Inst* t = type(current);
        if (!t)
            return fail(QStringLiteral("an access chain indexes an unknown type"));
        std::uint32_t& index = result.words[i];
        switch (t->op()) {
        case OpTypeStruct: {
            const auto member = constant(index);
            if (!member || *member + 2 >= t->size())
                return fail(QStringLiteral("a structure member index is not a constant"));
            current = (*t)[2 + *member];
            const Inst* next = type(current);
            // Only a block holds a runtime array, as its last member: the
            // base of the chain is the block.
            if (next && next->op() == OpTypeRuntimeArray) {
                if (i != 4)
                    return fail(QStringLiteral("a runtime array is not a member of its block"));
                runtime = std::pair(base, *member);
            }
            continue;
        }
        case OpTypeRuntimeArray:
            if (!runtime)
                return fail(QStringLiteral("a runtime array has no block to take its length from"));
            if (!clampIndex(index, 0, runtime->first, runtime->second, out))
                return false;
            runtime.reset();
            current = (*t)[2];
            continue;
        case OpTypeArray: {
            const auto length = constant((*t)[3]);
            if (!length || *length == 0)
                return fail(QStringLiteral("an array has a length that is not a constant"));
            if (!clampIndex(index, *length, 0, 0, out))
                return false;
            current = (*t)[2];
            continue;
        }
        case OpTypeVector:
        case OpTypeMatrix:
            if (!clampIndex(index, (*t)[3], 0, 0, out))
                return false;
            current = (*t)[2];
            continue;
        default:
            return fail(QStringLiteral("an access chain indexes a type that is not composite"));
        }
    }
    if (runtime)
        m_runtimeArrays[chain[2]] = *runtime;
    out.insert(out.end(), result.words.begin(), result.words.end());
    return true;
}

std::optional<QByteArray> Guard::run(const QByteArray& spirv, SpirvGuardStats* stats)
{
    if (spirv.size() % 4 != 0 || spirv.size() < 20) {
        fail(QStringLiteral("the module is not whole words"));
        return std::nullopt;
    }
    Words words(std::size_t(spirv.size()) / 4);
    std::memcpy(words.data(), spirv.constData(), std::size_t(spirv.size()));
    if (words[0] != Magic) {
        fail(QStringLiteral("the module is not SPIR-V in the byte order of this host"));
        return std::nullopt;
    }
    m_version = words[1];
    m_bound = words[3];
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16;
        if (count == 0 || at + count > words.size()) {
            fail(QStringLiteral("an instruction has a wrong word count"));
            return std::nullopt;
        }
        m_insts.push_back({Words(words.begin() + std::ptrdiff_t(at), words.begin() + std::ptrdiff_t(at + count))});
        at += count;
    }
    if (!analyze())
        return std::nullopt;

    // Pointer access chains need variable pointers or physical addresses,
    // which a stage cannot enable: their first index has no type to clamp to.
    for (std::size_t i = m_firstFunction; i < m_insts.size(); ++i) {
        if (m_insts[i].op() == OpPtrAccessChain || m_insts[i].op() == OpInBoundsPtrAccessChain) {
            fail(QStringLiteral("a pointer access chain"));
            return std::nullopt;
        }
    }

    // The function bodies, with the guards. The merge blocks that get a new
    // exit get their phis fixed after, as a merge block can come first.
    std::uint32_t label = 0;
    Words body;
    body.reserve(words.size() * 2);
    for (std::size_t i = m_firstFunction; i < m_insts.size(); ++i) {
        const Inst& inst = m_insts[i];
        switch (inst.op()) {
        case OpLabel:
            label = inst[1];
            break;
        case OpLoopMerge:
            if (!guardLoop(i, label, body))
                return std::nullopt;
            ++i; // the branch, which guardLoop() wrote
            continue;
        case OpAccessChain:
        case OpInBoundsAccessChain:
            if (!clampChain(inst, body))
                return std::nullopt;
            continue;
        default:
            break;
        }
        body.insert(body.end(), inst.words.begin(), inst.words.end());
    }

    // The merge blocks with a new exit. Each phi needs a value for it: the
    // value is never used, since the loop's results live in variables. A
    // loop that had no exit has a merge block that ends in OpUnreachable,
    // which the new exit must not reach: the function returns there. The
    // code after a loop that never ends never ran, so nothing is lost.
    if (!m_newExits.empty()) {
        Words patched;
        patched.reserve(body.size());
        std::uint32_t block = 0, returns = 0;
        for (std::size_t at = 0; at < body.size();) {
            const std::uint32_t count = body[at] >> 16;
            const std::uint32_t op = body[at] & 0xffffu;
            if (op == OpFunction)
                returns = body[at + 1];
            if (op == OpUnreachable && m_newExits.contains(block)) {
                const Inst* t = type(returns);
                const Inst end =
                    t && t->op() == OpTypeVoid ? make(OpReturn, {}) : make(OpReturnValue, {undefOf(returns)});
                patched.insert(patched.end(), end.words.begin(), end.words.end());
                at += count;
                continue;
            }
            patched.insert(patched.end(), body.begin() + std::ptrdiff_t(at), body.begin() + std::ptrdiff_t(at + count));
            if (op == OpLabel)
                block = body[at + 1];
            if (op == OpPhi) {
                if (const auto it = m_newExits.find(block); it != m_newExits.end()) {
                    const std::size_t start = patched.size() - count;
                    const std::uint32_t undef = undefOf(body[at + 1]);
                    for (std::uint32_t header : it->second)
                        patched.insert(patched.end(), {undef, header});
                    patched[start] = std::uint32_t(patched.size() - start) << 16 | OpPhi;
                }
            }
            at += count;
        }
        body = std::move(patched);
    }

    Words result(words.begin(), words.begin() + 5);
    result[3] = m_bound;
    for (std::size_t i = 0; i < m_firstFunction; ++i) {
        Inst inst = m_insts[i];
        // From SPIR-V 1.4 the interface of an entry point lists every
        // global variable that it uses.
        if (inst.op() == OpEntryPoint && m_counter && m_version >= Version14) {
            inst.words.push_back(m_counter);
            inst.words[0] = std::uint32_t(inst.size()) << 16 | OpEntryPoint;
        }
        result.insert(result.end(), inst.words.begin(), inst.words.end());
    }
    result.insert(result.end(), m_globals.begin(), m_globals.end());
    result.insert(result.end(), body.begin(), body.end());
    if (stats)
        *stats = m_stats;
    QByteArray bytes(qsizetype(result.size() * 4), Qt::Uninitialized);
    std::memcpy(bytes.data(), result.data(), result.size() * 4);
    return bytes;
}

} // namespace

std::optional<QByteArray> guardSpirv(const QByteArray& spirv, std::uint32_t loopLimit, QString* error,
                                     SpirvGuardStats* stats)
{
    return Guard(loopLimit, error).run(spirv, stats);
}

} // namespace AfterglowRender
