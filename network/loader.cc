#include "netd.h"
#include "program.h"
#include "pins.h"
#include <ubpf_int.h>
#include <elf.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ビルド時にSHA-256を照合した配布ELFだけを対象にする。
alignas(8)
#include "netd.inc"

static Map maps[21];
struct Program {
    char const *name;
    std::vector<ebpf_inst> original;
    std::map<unsigned, Map *> refs;
    ubpf_vm *vm;
    ubpf_jit_fn jit;
    ~Program() { if (vm) ubpf_destroy(vm); }
};
static Program programs[32];

Map *find_map(char const *name)
{
    for (auto &m : maps)
        if (m.name && !strcmp(m.name, name))
            return &m;
    return nullptr;
}

uint64_t run(char const *name, Context &context)
{
    for (auto &p : programs)
        if (p.name && !strcmp(p.name, name))
            return p.jit ? p.jit(&context, sizeof(context.fields)) : 0;
    std::abort();
}

// CLATは実ネットワークのTCへ接続しない。JIT時のHelper解決を通常のソケット処理と分ける。
static bool tc_helper(unsigned id, ubpf_vm const *)
{
    switch (id) {
    case 1: case 23: case 31: case 39: case 40: case 50: return true;
    default: return false;
    }
}

static bool compile(Program &p)
{
    if (p.jit) return true;
    auto code = p.original;
    for (auto const &ref : p.refs) {
        uintptr_t address = reinterpret_cast<uintptr_t>(ref.second);
        code[ref.first].imm = uint32_t(address);
        code[ref.first + 1].imm = address >> 32;
    }
    char *error = nullptr;
    auto check = !strncmp(p.name, "schedcls/", 9) ? tc_helper : valid_helper;
    p.vm = ubpf_create();
    if (!p.vm || ubpf_register_external_dispatcher(p.vm, helper, check) ||
        ubpf_load(p.vm, code.data(), code.size() * sizeof(ebpf_inst), &error) ||
        !(p.jit = ubpf_compile(p.vm, &error))) {
        printf("netd: %s: %s\n", p.name, error ? error : "VM initialization failed");
        free(error);
        return false;
    }
    return true;
}

static bool load_object(unsigned char *image, unsigned first_map, unsigned first_program, bool deferred)
{
    auto &elf = *reinterpret_cast<Elf64_Ehdr *>(image);
    if (memcmp(elf.e_ident, ELFMAG, SELFMAG) || elf.e_machine != 247 || elf.e_type != ET_REL)
        return false;
    auto sections = reinterpret_cast<Elf64_Shdr *>(image + elf.e_shoff);
    auto names = reinterpret_cast<char *>(image + sections[elf.e_shstrndx].sh_offset);
    unsigned defs = 0, symbols = 0;
    for (unsigned i = 1; i < elf.e_shnum; ++i) {
        if (!strcmp(names + sections[i].sh_name, "maps"))
            defs = i;
        if (sections[i].sh_type == SHT_SYMTAB)
            symbols = i;
    }
    if (!defs || !symbols)
        return false;
    auto &table = sections[symbols];
    auto syms = reinterpret_cast<Elf64_Sym *>(image + table.sh_offset);
    auto strings = reinterpret_cast<char *>(image + sections[table.sh_link].sh_offset);
    std::vector<Map *> by_symbol(table.sh_size / sizeof(Elf64_Sym));
    unsigned count = first_map;
    for (unsigned i = 0; i < by_symbol.size(); ++i) {
        auto &s = syms[i];
        if (s.st_shndx != defs || ELF64_ST_TYPE(s.st_info) != STT_OBJECT)
            continue;
        if (count == std::size(maps) || s.st_size < 20)
            return false;
        auto &m = maps[count++];
        m.name = strings + s.st_name;
        // Androidのmap定義の先頭5フィールドだけを使い、所有者等のメタデータは除く。
        auto fields = reinterpret_cast<uint32_t *>(image + sections[defs].sh_offset + s.st_value);
        m.kind = fields[0];
        m.keys = fields[1];
        m.values = fields[2];
        m.limit = fields[3];
        m.flags = fields[4];
        if (m.keys > sizeof(Map::Key) || m.values > sizeof(Map::Value) ||
            (m.kind != Hash && m.kind != Array && m.kind != Lpm && m.kind != Ring))
            return false;
        by_symbol[i] = &m;
    }

    // バージョン別の候補も独立してロードし、Mapの実体だけを共有する。
    unsigned loaded = first_program, relocations = 0;
    for (unsigned i = 1; i < elf.e_shnum; ++i) {
        auto &s = sections[i];
        if (!(s.sh_flags & SHF_EXECINSTR) || !s.sh_size)
            continue;
        if (loaded == std::size(programs) || s.sh_size % sizeof(ebpf_inst))
            return false;
        std::vector<ebpf_inst> code(s.sh_size / sizeof(ebpf_inst));
        memcpy(code.data(), image + s.sh_offset, s.sh_size);
        auto &p = programs[loaded++];
        p.original = std::move(code);
        for (unsigned j = 1; j < elf.e_shnum; ++j) {
            auto &r = sections[j];
            if (r.sh_type != SHT_REL || r.sh_info != i)
                continue;
            auto rel = reinterpret_cast<Elf64_Rel *>(image + r.sh_offset);
            for (unsigned k = 0; k < r.sh_size / sizeof(*rel); ++k) {
                auto index = ELF64_R_SYM(rel[k].r_info);
                auto pc = rel[k].r_offset / sizeof(ebpf_inst);
                if (ELF64_R_TYPE(rel[k].r_info) != 1 || index >= by_symbol.size() ||
                    !by_symbol[index] || pc + 1 >= p.original.size() || p.original[pc].opcode != EBPF_OP_LDDW)
                    return false;
                p.refs[pc] = by_symbol[index];
                ++relocations;
            }
        }
        p.name = names + s.sh_name;
        if (!deferred && !compile(p))
            return false;
    }
    printf("netd: %u programs, %u maps, %u relocations, JIT=%s\n", loaded - first_program, count - first_map, relocations,
           deferred ? "on demand" : "eager");
    return loaded == (first_program ? 32u : 27u) && count == (first_map ? 21u : 19u);
}

bool load_netd(bool deferred)
{
    return load_object(netd_o, 0, 0, deferred)
        && (!deferred || load_object(clatd_o, 19, 27, true));
}

namespace Capcomp {
bool program_lengths(unsigned id, unsigned &jit, unsigned &translated)
{
    if (!id || id > std::size(hooks)) return false;
    for (auto const &p : programs)
        if (p.name && !strcmp(p.name, hooks[id - 1].section)) {
            jit = p.jit ? p.vm->jitted_size : 0;
            translated = p.original.size() * sizeof(ebpf_inst);
            return true;
        }
    return false;
}

// ローダーが書いたfdとVMが使うポインタは異なる。双方をMap IDに揃えて全命令を照合する。
// ゲスト由来のバイト列をJITに渡さず、検証済み配布ELFの同じプログラムを共有する。
unsigned match_program(unsigned length, unsigned offset, unsigned candidates, Instructions const &code)
{
    if (offset >= length) return 0;
    unsigned result = 0;
    for (unsigned i = 0; i < std::size(hooks); ++i) {
        if (!(candidates & (1u << i))) continue;
        for (auto &p : programs) {
            if (p.original.size() != length || strcmp(p.name, hooks[i].section)) continue;
            bool match = true;
            for (unsigned j = 0; j < std::size(code.words) && j < length - offset; ++j) {
                auto pc = offset + j;
                auto inst = p.original[pc];
                auto ref = p.refs.find(pc);
                if (ref != p.refs.end()) {
                    inst.src = 1;
                    inst.imm = ref->second->id;
                }
                if (memcmp(&inst, &code.words[j], sizeof(inst))) {
                    match = false;
                    break;
                }
            }
            // 最終ブロックで初めて配布版の命令をJITする。同じ命令列の別フックも共有可能。
            if (match && (length - offset > std::size(code.words) || compile(p)))
                result |= 1u << i;
        }
    }
    return result;
}
}
