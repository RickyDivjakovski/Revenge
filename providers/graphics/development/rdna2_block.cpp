#include "rdna2_block.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace revenge::development {
namespace {
constexpr unsigned max_words = 128;
constexpr unsigned max_values = 2048;
constexpr unsigned scalar_registers = 106; // Normal SGPRs s0-s105.
constexpr unsigned vector_registers = 256;
constexpr unsigned max_lds_words = 8192; // D3D12 compute group-shared limit.
enum class Op {
    Invalid, Input, Move, Not, SignedMax, ShiftRight, SignedShiftRight, ShiftLeft,
    And, Or, Xor, Add, Carry, Extract, Insert, Mad24, Median, Equal, Nonzero, Select, LaneSelect,
    SignedLess, UnsignedLess, FloatLess, FloatEqual, FloatUnordered, Subtract, Multiply,
    SignedToFloat, UnsignedToFloat, FloatToSigned, FloatToUnsigned,
    PredicateNot, PredicateAnd, PredicateOr, PredicateSelect,
    End, Branch, BranchScc0, BranchScc1,
    LdsRead, LdsWrite, LdsAdd, LdsAddReturn, WaitLds, SyncGroup, NarrowExec, RestoreExec,
};
enum class Bank { Scalar, Vector, Scc, Vcc, None };
enum class Type { Bits, Predicate };
struct Decoded {
    Op op = Op::Invalid;
    Bank bank = Bank::Vector;
    unsigned dst = 0, count = 0;
    std::array<unsigned, 3> selectors{};
    bool literal = false;
    uint32_t immediate = 0;
};
struct Instruction {
    Decoded decoded;
    unsigned next = 0;
    unsigned target = 0;
};
struct Value {
    unsigned ref = 0; // Zero references an immediate instead of an SSA definition.
    uint32_t bits = 0;
    Type type = Type::Bits;
    bool operator==(const Value& other) const {
        return ref == other.ref && bits == other.bits && type == other.type;
    }
};
constexpr Value predicate(bool result) { return {0, result, Type::Predicate}; }
struct Node {
    Op op{};
    std::array<Value, 3> args{};
    Type type = Type::Bits;
    unsigned offset = 0;
};

uint32_t word(const uint8_t* bytes) {
    return uint32_t{bytes[0]} | (uint32_t{bytes[1]} << 8) |
        (uint32_t{bytes[2]} << 16) | (uint32_t{bytes[3]} << 24);
}

Op vector_binary(unsigned op) {
    switch (op) {
    case 1: return Op::LaneSelect;      // V_CNDMASK_B32
    case 18: return Op::SignedMax;       // V_MAX_I32
    case 22: return Op::ShiftRight;      // V_LSHRREV_B32
    case 24: return Op::SignedShiftRight;
    case 26: return Op::ShiftLeft;
    case 27: return Op::And;
    case 28: return Op::Or;
    case 29: return Op::Xor;
    case 37: return Op::Add;             // V_ADD_NC_U32
    case 38: return Op::Subtract;        // V_SUB_NC_U32
    default: return Op::Invalid;
    }
}

Op vector_unary(unsigned op) {
    switch (op) {
    case 1: return Op::Move;
    case 5: return Op::SignedToFloat;
    case 6: return Op::UnsignedToFloat;
    case 7: return Op::FloatToUnsigned;
    case 8: return Op::FloatToSigned;
    case 55: return Op::Not;
    default: return Op::Invalid;
    }
}

Op vector_compare(unsigned op) {
    switch (op) {
    case 1: return Op::FloatLess;       // V_CMP_LT_F32
    case 2: return Op::FloatEqual;      // V_CMP_EQ_F32
    case 8: return Op::FloatUnordered;  // V_CMP_U_F32
    case 129: return Op::SignedLess;    // V_CMP_LT_I32
    case 193: return Op::UnsignedLess;  // V_CMP_LT_U32
    default: return Op::Invalid;
    }
}

Op scalar_binary(unsigned op) {
    switch (op) {
    case 0: return Op::Add;            // S_ADD_U32
    case 10: return Op::Select;        // S_CSELECT_B32
    case 14: return Op::And;           // S_AND_B32
    case 16: return Op::Or;            // S_OR_B32
    case 18: return Op::Xor;           // S_XOR_B32
    default: return Op::Invalid;
    }
}

bool bitwise(Op op) { return op == Op::And || op == Op::Or || op == Op::Xor; }

bool branches(Op op) {
    return op == Op::Branch || op == Op::BranchScc0 || op == Op::BranchScc1;
}

bool lds_access(Op op) {
    return op == Op::LdsRead || op == Op::LdsWrite || op == Op::LdsAdd || op == Op::LdsAddReturn;
}

bool has_effect(Op op) { return lds_access(op) || op == Op::WaitLds || op == Op::SyncGroup; }

HRESULT decode_lds(uint32_t first, uint32_t second, Decoded& d) {
    if ((first & 0x30000u) || (second & 0x00ff0000u)) return E_NOTIMPL; // GDS or unused fields.
    Op op;
    switch ((first >> 18) & 255u) {
    case 0: op = Op::LdsAdd; break;
    case 13: op = Op::LdsWrite; break;
    case 32: op = Op::LdsAddReturn; break;
    case 54: op = Op::LdsRead; break;
    default: return E_NOTIMPL;
    }
    const bool returns = op == Op::LdsRead || op == Op::LdsAddReturn;
    const unsigned data = (second >> 8) & 255u;
    const unsigned dst = second >> 24;
    if ((!returns && dst != 0) || (op == Op::LdsRead && data != 0)) return E_NOTIMPL;
    d = {op, returns ? Bank::Vector : Bank::None, dst, op == Op::LdsRead ? 1u : 2u,
        {256u + (second & 255u), 256u + data}, false, first & 65535u};
    return (d.immediate & 3u) ? E_NOTIMPL : S_OK;
}

// Encoding layouts and opcode values follow the GFX10.3 definition.
HRESULT decode(const uint8_t*& cursor, const uint8_t* end, Decoded& d) {
    const uint32_t first = word(cursor);
    cursor += 4;
    if ((first & 0xff800000u) == 0xbe800000u) {
        if (first == 0xbefe04c1u) { // S_MOV_B64 exec, -1
            d.op = Op::RestoreExec;
            return S_OK;
        }
        const unsigned op = (first >> 8) & 255u;
        d = {op == 3 ? Op::Move : Op::Invalid, Bank::Scalar, (first >> 16) & 127u, 1, {first & 255u}};
    } else if ((first & 0xff800000u) == 0xbf000000u) {
        const unsigned op = (first >> 16) & 127u;
        d = {op == 6 ? Op::Equal : (op == 10 ? Op::UnsignedLess : Op::Invalid),
            Bank::Scc, 0, 2, {first & 255u, (first >> 8) & 255u}};
    } else if ((first & 0xff800000u) == 0xbf800000u) {
        const unsigned op = (first >> 16) & 127u;
        d.immediate = first & 65535u;
        switch (op) {
        case 1: if (!d.immediate) d.op = Op::End; break;  // S_ENDPGM
        case 2: d.op = Op::Branch; break;                // S_BRANCH
        case 4: d.op = Op::BranchScc0; break;            // S_CBRANCH_SCC0
        case 5: d.op = Op::BranchScc1; break;            // S_CBRANCH_SCC1
        case 10: if (!d.immediate) d.op = Op::SyncGroup; break;
        case 12: if (d.immediate == 0 || d.immediate == 0xc07fu) d.op = Op::WaitLds; break;
        }
    } else if ((first >> 30) == 2) {
        const unsigned op = (first >> 23) & 127u;
        d = {scalar_binary(op), Bank::Scalar,
            (first >> 16) & 127u, 2, {first & 255u, (first >> 8) & 255u}};
    } else if ((first >> 26) == 0x36u) {
        if (end - cursor < 4) return E_INVALIDARG;
        const uint32_t second = word(cursor);
        cursor += 4;
        return decode_lds(first, second, d);
    } else if ((first >> 26) == 0x35u) {
        if (end - cursor < 4) return E_INVALIDARG;
        const uint32_t sources = word(cursor);
        cursor += 4;
        if ((first & 0xff00u) || (sources >> 27)) return E_NOTIMPL;
        const unsigned op = (first >> 16) & 1023u;
        Op semantic = Op::Invalid;
        switch (op) {
        case 323: semantic = Op::Mad24; break;
        case 328: semantic = Op::Extract; break;
        case 330: semantic = Op::Insert; break;
        case 345: semantic = Op::Median; break;
        case 361:
            if (sources >> 18) return E_NOTIMPL; // Two-source VOP3.
            semantic = Op::Multiply;
            break;
        }
        d = {semantic, Bank::Vector, first & 255u, semantic == Op::Multiply ? 2u : 3u,
            {sources & 511u, (sources >> 9) & 511u, (sources >> 18) & 511u}};
    } else if ((first >> 25) == 63u) {
        const unsigned op = (first >> 9) & 255u;
        d = {vector_unary(op), Bank::Vector,
            (first >> 17) & 255u, 1, {first & 511u}};
    } else if ((first >> 25) == 62u) {
        const auto op = (first >> 17) & 255u;
        d = {op == 209 ? Op::NarrowExec : vector_compare(op), Bank::Vcc, 0, 2,
            {first & 511u, 256u + ((first >> 9) & 255u)}};
    } else {
        d = {vector_binary(first >> 25), Bank::Vector, (first >> 17) & 255u, 2,
            {first & 511u, 256u + ((first >> 9) & 255u)}};
    }
    if (d.op == Op::Invalid || (d.bank == Bank::Scalar && d.dst >= scalar_registers)) return E_NOTIMPL;
    for (unsigned i = 0; i < d.count; ++i) {
        const unsigned selector = d.selectors[i];
        if (selector == 255 && !d.literal) {
            if (end - cursor < 4) return E_INVALIDARG;
            d.literal = true;
            d.immediate = word(cursor);
            cursor += 4;
        } else if ((selector < 128 && selector >= scalar_registers) ||
                   (selector > 208 && selector < 255)) {
            return E_NOTIMPL;
        }
    }
    return S_OK;
}

struct Registers {
    std::array<std::optional<Value>, scalar_registers> scalar{};
    std::array<std::optional<Value>, vector_registers> vector{};
    std::optional<Value> scc;
    std::optional<Value> vcc;
    Value reachable = predicate(true);
    Value exec = predicate(true);
    std::bitset<vector_registers> pending;
    bool lds_pending = false;

    std::optional<Value> operand(unsigned selector, const Decoded& d) const {
        if (selector >= 256) {
            const unsigned index = selector - 256;
            return pending[index] ? std::nullopt : vector[index];
        }
        if (selector < scalar_registers) return scalar[selector];
        if (selector <= 192) return Value{0, selector - 128};
        if (selector <= 208) return Value{0, 192u - selector};
        return Value{0, d.immediate}; // Only the literal selector passed decoding.
    }
};

struct Program {
    std::vector<Node> nodes = std::vector<Node>(4); // IDs 1-3 are the two vector inputs and uniform s0.
    bool full = false;
    unsigned lds_words = 0;

    Value define(Op op, const std::array<Value, 3>& args, Type type = Type::Bits, unsigned offset = 0) {
        if (op == Op::Move) return args[0];
        if (op == Op::Select || op == Op::PredicateSelect) {
            if (args[0] == args[1]) return args[0];
            if (!args[2].ref) return args[args[2].bits ? 0 : 1];
        }
        if (op == Op::PredicateNot && !args[0].ref) return predicate(!args[0].bits);
        if (op == Op::Nonzero && !args[0].ref) return predicate(args[0].bits != 0);
        if (op == Op::Not && !args[0].ref) return Value{0, ~args[0].bits};
        if (bitwise(op) && args[0] == args[1]) return op == Op::Xor ? Value{} : args[0];
        if (op == Op::PredicateAnd || op == Op::PredicateOr) {
            if (args[0] == args[1]) return args[0];
            const bool decisive = op == Op::PredicateOr;
            for (unsigned i = 0; i < 2; ++i) {
                if (!args[i].ref) return (args[i].bits != 0) == decisive ? args[i] : args[1 - i];
            }
        }
        if (!args[0].ref && !args[1].ref) {
            const uint32_t a = args[0].bits, b = args[1].bits;
            if (op == Op::Add) return Value{0, a + b};
            if (op == Op::Subtract) return Value{0, a - b};
            if (op == Op::Multiply) return Value{0, a * b};
            if (op == Op::And) return Value{0, a & b};
            if (op == Op::Or) return Value{0, a | b};
            if (op == Op::Xor) return Value{0, a ^ b};
            if (op == Op::Carry) return predicate(b > ~a);
            if (op == Op::Equal) return predicate(a == b);
            if (op == Op::UnsignedLess) return predicate(a < b);
        }
        if (nodes.size() == max_values) {
            full = true;
            return {0, 0, type};
        }
        const unsigned id = static_cast<unsigned>(nodes.size());
        nodes.push_back({op, args, type, offset});
        return {id, 0, type};
    }

    HRESULT append(Registers& registers, const Decoded& d) {
        if (d.op == Op::RestoreExec) {
            registers.exec = predicate(true);
            return S_OK;
        }
        if (d.op == Op::WaitLds) {
            if (registers.lds_pending) define(Op::WaitLds, {});
            registers.pending.reset();
            registers.lds_pending = false;
            return full ? E_NOTIMPL : S_OK;
        }
        if (d.op == Op::SyncGroup) {
            if (registers.lds_pending) return E_INVALIDARG;
            if (nodes.back().op == Op::WaitLds) nodes.back().op = Op::SyncGroup;
            else define(Op::SyncGroup, {});
            return full ? E_NOTIMPL : S_OK;
        }
        if (d.bank == Bank::Vector && registers.pending[d.dst]) return E_INVALIDARG;
        std::array<Value, 3> args{};
        for (unsigned i = 0; i < d.count; ++i) {
            const auto value = registers.operand(d.selectors[i], d);
            if (!value) return E_INVALIDARG;
            args[i] = *value;
        }
        if (d.op == Op::NarrowExec) {
            const Value comparison = define(Op::UnsignedLess, args, Type::Predicate);
            registers.exec = define(Op::PredicateAnd, {registers.exec, comparison}, Type::Predicate);
            return full ? E_NOTIMPL : S_OK;
        }
        const bool masked = !(registers.exec == predicate(true));
        if (masked && d.bank == Bank::Vcc) return E_NOTIMPL;
        if (masked && d.bank == Bank::Vector && !registers.vector[d.dst]) return E_NOTIMPL;
        const bool access = lds_access(d.op);
        if (access) {
            args[2] = registers.exec;
            registers.lds_pending = true;
            if (d.bank == Bank::Vector) registers.pending.set(d.dst);
        }
        if (d.op == Op::Select || d.op == Op::LaneSelect) {
            const auto& condition = d.op == Op::Select ? registers.scc : registers.vcc;
            if (!condition) return E_INVALIDARG;
            args[2] = *condition;
        }
        if (d.op == Op::LaneSelect) std::swap(args[0], args[1]);
        const bool comparison = d.bank == Bank::Scc || d.bank == Bank::Vcc;
        const Value result = define(d.op == Op::LaneSelect ? Op::Select : d.op, args,
            comparison ? Type::Predicate : Type::Bits, access ? d.immediate : 0);
        switch (d.bank) {
        case Bank::Vector:
            registers.vector[d.dst] = masked
                ? define(Op::Select, {result, *registers.vector[d.dst], registers.exec}) : result;
            break;
        case Bank::Scc: registers.scc = result; break;
        case Bank::Vcc: registers.vcc = result; break;
        case Bank::Scalar:
            registers.scalar[d.dst] = result;
            if (d.op == Op::Add) registers.scc = define(Op::Carry, args, Type::Predicate);
            else if (bitwise(d.op)) registers.scc = define(Op::Nonzero, {result}, Type::Predicate);
            break;
        case Bank::None: break;
        }
        return full ? E_NOTIMPL : S_OK;
    }

    std::optional<Value> merge(std::optional<Value> a, std::optional<Value> b, Value choose_a) {
        if (!a || !b) return std::nullopt;
        const Op select = a->type == Type::Bits ? Op::Select : Op::PredicateSelect;
        return define(select, {*a, *b, choose_a}, a->type);
    }

    void join(std::optional<Registers>& block, const Registers& incoming) {
        if (incoming.reachable == predicate(false)) return;
        if (!block) {
            block = incoming;
            return;
        }
        const Value edge = incoming.reachable;
        for (unsigned i = 0; i < scalar_registers; ++i)
            block->scalar[i] = merge(incoming.scalar[i], block->scalar[i], edge);
        for (unsigned i = 0; i < vector_registers; ++i)
            block->vector[i] = merge(incoming.vector[i], block->vector[i], edge);
        block->scc = merge(incoming.scc, block->scc, edge);
        block->vcc = merge(incoming.vcc, block->vcc, edge);
        block->reachable = define(Op::PredicateOr, {block->reachable, edge}, Type::Predicate);
    }
};

// The supported register operations are pure. Acyclic predecessor states can be
// combined with selects without introducing speculative memory or wave operations.
HRESULT lower_program(const std::array<Instruction, max_words>& tape, unsigned count,
    const std::bitset<max_words + 1>& leaders, unsigned result_register, Program& program, Value& result) {
    std::array<unsigned, max_words + 1> block_indices{};
    unsigned block_count = 0;
    for (unsigned pc = 0; pc <= count; ++pc)
        if (leaders[pc]) block_indices[pc] = block_count++;
    std::vector<std::optional<Registers>> incoming(block_count);
    Registers entry;
    entry.vector[0] = Value{1};
    entry.vector[1] = Value{2};
    entry.scalar[0] = Value{3};
    incoming[0] = entry;

    std::optional<Value> output;
    for (unsigned pc = 0; pc < count;) {
        if (!leaders[pc] || !incoming[block_indices[pc]]) {
            pc = tape[pc].next;
            continue;
        }
        Registers registers = std::move(*incoming[block_indices[pc]]);
        do {
            const Instruction& instruction = tape[pc];
            const auto op = instruction.decoded.op;
            pc = instruction.next;
            if (branches(op)) {
                if (op == Op::Branch) {
                    program.join(incoming[block_indices[instruction.target]], registers);
                } else {
                    if (!registers.scc) return E_INVALIDARG;
                    const Value scc = *registers.scc;
                    const Value inverse = program.define(Op::PredicateNot, {scc}, Type::Predicate);
                    const Value reach = registers.reachable;
                    registers.reachable = program.define(Op::PredicateAnd,
                        {reach, op == Op::BranchScc1 ? scc : inverse}, Type::Predicate);
                    program.join(incoming[block_indices[instruction.target]], registers);
                    registers.reachable = program.define(Op::PredicateAnd,
                        {reach, op == Op::BranchScc1 ? inverse : scc}, Type::Predicate);
                    program.join(incoming[block_indices[pc]], registers);
                }
                break;
            }
            if (op != Op::End) {
                const HRESULT hr = program.append(registers, instruction.decoded);
                if (FAILED(hr)) return hr;
            }
            if (op == Op::End || pc == count) {
                if (registers.lds_pending || !(registers.exec == predicate(true))) return E_INVALIDARG;
                const auto value = registers.vector[result_register];
                if (!value) return E_INVALIDARG;
                output = output ? program.merge(value, output, registers.reachable) : value;
                break;
            }
            if (leaders[pc]) {
                program.join(incoming[block_indices[pc]], registers);
                break;
            }
        } while (true);
        if (program.full) return E_NOTIMPL;
    }
    if (!output) return E_INVALIDARG;
    result = *output;
    return S_OK;
}

std::string text(Value value) {
    if (value.ref) return "r" + std::to_string(value.ref);
    if (value.type == Type::Predicate) return value.bits ? "true" : "false";
    return std::to_string(value.bits) + "u";
}

std::string expression(const Node& n) {
    const auto a = text(n.args[0]), b = text(n.args[1]), c = text(n.args[2]);
    switch (n.op) {
    case Op::Not: return "~" + a;
    case Op::SignedMax: return "asuint(max(asint(" + a + "), asint(" + b + ")))";
    case Op::ShiftRight: return b + " >> (" + a + " & 31u)";
    case Op::SignedShiftRight: return "asuint(asint(" + b + ") >> (" + a + " & 31u))";
    case Op::ShiftLeft: return b + " << (" + a + " & 31u)";
    case Op::And: return a + " & " + b;
    case Op::Or: return a + " | " + b;
    case Op::Xor: return a + " ^ " + b;
    case Op::Add: return a + " + " + b;
    case Op::Subtract: return a + " - " + b;
    case Op::Multiply: return a + " * " + b;
    case Op::SignedToFloat: return "asuint(float(asint(" + a + ")))";
    case Op::UnsignedToFloat: return "asuint(float(" + a + "))";
    case Op::FloatToSigned: return "revenge_rdna2_ftoi(" + a + ")";
    case Op::FloatToUnsigned: return "revenge_rdna2_ftou(" + a + ")";
    case Op::Carry: return b + " > ~" + a;
    case Op::Equal: return a + " == " + b;
    case Op::Nonzero: return a + " != 0u";
    case Op::SignedLess: return "asint(" + a + ") < asint(" + b + ")";
    case Op::UnsignedLess: return a + " < " + b;
    case Op::FloatLess: return "revenge_rdna2_flt(" + a + ", " + b + ")";
    case Op::FloatEqual: return "revenge_rdna2_feq(" + a + ", " + b + ")";
    case Op::FloatUnordered: return "revenge_rdna2_unordered(" + a + ", " + b + ")";
    case Op::PredicateNot: return "!" + a;
    case Op::PredicateAnd: return a + " && " + b;
    case Op::PredicateOr: return a + " || " + b;
    case Op::PredicateSelect:
    case Op::Select: return c + " ? " + a + " : " + b;
    case Op::Extract: return "(" + a + " >> (" + b + " & 31u)) & ((1u << (" + c + " & 31u)) - 1u)";
    case Op::Insert: return "(" + a + " & " + b + ") | (~" + a + " & " + c + ")";
    case Op::Mad24: return "(" + a + " & 0xffffffu) * (" + b + " & 0xffffffu) + " + c;
    case Op::Median: return "max(min(" + a + ", " + b + "), min(max(" + a + ", " + b + "), " + c + "))";
    default: return {};
    }
}

void emit_effect(std::string& body, const Node& node, unsigned id, unsigned lds_words) {
    if (node.op == Op::WaitLds || node.op == Op::SyncGroup) {
        body += node.op == Op::WaitLds ? "GroupMemoryBarrier();\n" : "GroupMemoryBarrierWithGroupSync();\n";
        return;
    }
    const auto address = text(node.args[0]);
    const auto value = text(node.args[1]);
    const auto result = text(Value{id});
    const bool returns = node.op == Op::LdsRead || node.op == Op::LdsAddReturn;
    if (returns) body += "uint " + result + " = 0u;\n";
    if (node.offset >= 4 * lds_words || node.args[2] == predicate(false)) return;
    const auto cell = "revenge_rdna2_lds[(" + address + " >> 2u) + " + std::to_string(node.offset / 4) + "u]";
    body += "if (";
    if (!(node.args[2] == predicate(true))) body += text(node.args[2]) + " && ";
    body += "(" + address + " & 3u) == 0u && " + address + " < " +
        std::to_string(4 * lds_words - node.offset) + "u) { ";
    switch (node.op) {
    case Op::LdsRead: body += result + " = " + cell; break;
    case Op::LdsWrite: body += cell + " = " + value; break;
    case Op::LdsAdd: body += "InterlockedAdd(" + cell + ", " + value + ")"; break;
    case Op::LdsAddReturn: body += "InterlockedAdd(" + cell + ", " + value + ", " + result + ")"; break;
    default: break;
    }
    body += "; }\n";
}

std::string emit(const Program& program, Value result) {
    std::bitset<max_values> live;
    live.set(result.ref);
    bool floating = false;
    bool conversions = false;
    for (unsigned id = static_cast<unsigned>(program.nodes.size()); id-- > 4;) {
        const auto& node = program.nodes[id];
        if (!live[id] && !has_effect(node.op)) continue;
        live.set(id);
        for (Value arg : node.args) live.set(arg.ref);
        floating |= node.op == Op::FloatLess || node.op == Op::FloatEqual || node.op == Op::FloatUnordered;
        conversions |= node.op == Op::FloatToSigned || node.op == Op::FloatToUnsigned;
    }
    // Integer bit ordering preserves subnormals and NaN classification even when
    // the host shader compiler's floating point mode flushes subnormals to zero.
    std::string body;
    if (floating) body = R"hlsl(
#ifndef REVENGE_RDNA2_FLOAT_PREDICATES
#define REVENGE_RDNA2_FLOAT_PREDICATES
bool revenge_rdna2_unordered(uint a, uint b) {
    return (a & 0x7fffffffu) > 0x7f800000u || (b & 0x7fffffffu) > 0x7f800000u;
}
bool revenge_rdna2_feq(uint a, uint b) {
    return !revenge_rdna2_unordered(a, b) && (a == b || ((a | b) & 0x7fffffffu) == 0u);
}
bool revenge_rdna2_flt(uint a, uint b) {
    uint ka = a ^ ((a & 0x80000000u) != 0u ? 0xffffffffu : 0x80000000u);
    uint kb = b ^ ((b & 0x80000000u) != 0u ? 0xffffffffu : 0x80000000u);
    return !revenge_rdna2_unordered(a, b) && ((a | b) & 0x7fffffffu) != 0u && ka < kb;
}
#endif
)hlsl";
    if (conversions) body += R"hlsl(
#ifndef REVENGE_RDNA2_FLOAT_CONVERSIONS
#define REVENGE_RDNA2_FLOAT_CONVERSIONS
uint revenge_rdna2_trunc_abs(uint magnitude) {
    if (magnitude < 0x3f800000u) return 0u;
    uint exponent = (magnitude >> 23u) - 127u;
    uint mantissa = (magnitude & 0x7fffffu) | 0x800000u;
    return exponent >= 23u ? mantissa << (exponent - 23u) : mantissa >> (23u - exponent);
}
uint revenge_rdna2_ftoi(uint bits) {
    uint magnitude = bits & 0x7fffffffu;
    if (magnitude > 0x7f800000u) return 0u;
    bool negative = (bits & 0x80000000u) != 0u;
    if (magnitude >= 0x4f000000u) return negative ? 0x80000000u : 0x7fffffffu;
    uint value = revenge_rdna2_trunc_abs(magnitude);
    return negative ? 0u - value : value;
}
uint revenge_rdna2_ftou(uint bits) {
    if (bits > 0x7f800000u) return 0u;
    if (bits >= 0x4f800000u) return 0xffffffffu;
    return revenge_rdna2_trunc_abs(bits);
}
#endif
)hlsl";
    if (program.lds_words) body += "groupshared uint revenge_rdna2_lds[" + std::to_string(program.lds_words) + "];\n";
    body += "uint revenge_rdna2(uint r1, uint r2, uint r3) {\n";
    for (unsigned id = 4; id < program.nodes.size(); ++id) {
        if (!live[id]) continue;
        const auto& n = program.nodes[id];
        if (has_effect(n.op)) {
            emit_effect(body, n, id, program.lds_words);
            continue;
        }
        body += n.type == Type::Predicate ? "bool " : "uint ";
        body += text(Value{id}) + " = " + expression(n) + ";\n";
    }
    return body + "return " + text(result) + ";\n}\n";
}

HRESULT lower(const void* bytes, size_t size, unsigned result_register, unsigned lds_words, std::string& source) {
    if (!bytes || !size || size % 4 || size / 4 > max_words || result_register >= vector_registers) return E_INVALIDARG;
    try {
        Program program;
        program.lds_words = lds_words;
        const auto* start = static_cast<const uint8_t*>(bytes);
        auto* cursor = start;
        const auto* end = cursor + size;
        const unsigned count = static_cast<unsigned>(size / 4);
        program.nodes.reserve(2 * count + 4);
        std::array<Instruction, max_words> tape{};
        std::bitset<max_words + 1> leaders;
        leaders.set(0);
        while (cursor < end) {
            auto& instruction = tape[(cursor - start) / 4];
            const HRESULT decoded = decode(cursor, end, instruction.decoded);
            if (FAILED(decoded)) return decoded;
            instruction.next = static_cast<unsigned>((cursor - start) / 4);
            const Op op = instruction.decoded.op;
            if (!lds_words && (has_effect(op) || op == Op::NarrowExec || op == Op::RestoreExec)) return E_NOTIMPL;
            if (branches(op)) {
                if (lds_words) return E_NOTIMPL;
                const unsigned displacement = instruction.decoded.immediate;
                if (displacement & 0x8000u) return E_NOTIMPL;
                instruction.target = instruction.next + displacement;
                if (instruction.target >= count || instruction.next >= count) return E_INVALIDARG;
                leaders.set(instruction.target);
                leaders.set(instruction.next);
            } else if (op == Op::End) {
                if (lds_words && instruction.next != count) return E_INVALIDARG;
                leaders.set(instruction.next);
            }
        }
        for (unsigned pc = 0; pc < count; ++pc)
            if (leaders[pc] && !tape[pc].next) return E_INVALIDARG;
        Value result;
        const HRESULT lowered = lower_program(tape, count, leaders, result_register, program, result);
        if (FAILED(lowered)) return lowered;
        source = emit(program, result);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}
}

HRESULT lower_rdna2_block(const void* bytes, size_t size, unsigned result_register, std::string& source) {
    return lower(bytes, size, result_register, 0, source);
}

HRESULT lower_rdna2_workgroup(const void* bytes, size_t size, unsigned result_register,
    unsigned lds_words, std::string& source) {
    if (!lds_words || lds_words > max_lds_words) return E_INVALIDARG;
    return lower(bytes, size, result_register, lds_words, source);
}
}
