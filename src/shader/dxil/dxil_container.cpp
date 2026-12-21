#include "shader/dxil/dxil_container.h"

#include <stdio.h>
#include <string.h>

#include "shader/dxil/dxil_module.h"

// --- retail hash
// ---------------------------------------------------------------------------------------------
//
// MD5's compression function (RFC 1321) with DXC's own final block layout (DxilHash.cpp,
// ComputeHashRetail; University of Illinois/NCSA license, see THIRD_PARTY.md): instead of MD5's
// padding, the last block starts with the message length in bits (32-bit), followed by the remaining
// bytes and 0x80, and ends with (length * 2) | 1. When the remaining bytes leave no room, they and 0x80
// fill one block and the two length words go into an extra block of zeros.

static const u32 k_md5_sine[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static const u8 k_md5_shift[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};

static void md5_block(u32 state[4], const u8* block) {
    u32 x[16];
    memcpy(x, block, 64);
    u32 a = state[0], b = state[1], c = state[2], d = state[3];
    for (u32 i = 0; i < 64; i++) {
        u32 round = i / 16;
        u32 f, g;
        switch (round) {
        case 0:
            f = (b & c) | (~b & d);
            g = i;
            break;
        case 1:
            f = (b & d) | (c & ~d);
            g = (5 * i + 1) & 15;
            break;
        case 2:
            f = b ^ c ^ d;
            g = (3 * i + 5) & 15;
            break;
        default:
            f = c ^ (b | ~d);
            g = (7 * i) & 15;
            break;
        }
        u32 s = k_md5_shift[round][i & 3];
        u32 t = a + f + k_md5_sine[i] + x[g];
        a = d;
        d = c;
        c = b;
        b += (t << s) | (t >> (32 - s));
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void dxil_hash_retail(const u8* data, u32 size, u8 digest[16]) {
    u32 state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    u32 whole = size / 64;
    for (u32 i = 0; i < whole; i++)
        md5_block(state, data + (usize)i * 64);
    const u8* tail = data + (usize)whole * 64;
    u32 rest = size % 64;
    u32 bits = size << 3;
    u32 last = (size << 1) | 1;
    u8 block[64];
    memset(block, 0, sizeof(block));
    if (rest < 56) {
        memcpy(block, &bits, 4);
        memcpy(block + 4, tail, rest);
        block[4 + rest] = 0x80;
        memcpy(block + 60, &last, 4);
        md5_block(state, block);
    } else {
        memcpy(block, tail, rest);
        block[rest] = 0x80;
        md5_block(state, block);
        memset(block, 0, sizeof(block));
        memcpy(block, &bits, 4);
        memcpy(block + 60, &last, 4);
        md5_block(state, block);
    }
    memcpy(digest, state, 16);
}

// --- signatures --------------------------------------------------------------------------------------------

// DxilProgramSigSemantic (D3D_NAME) of a semantic kind.
static u32 system_value(DxilSemanticKind kind) {
    switch (kind) {
    case DXIL_SEM_POSITION:
        return 1;
    case DXIL_SEM_CLIP_DISTANCE:
        return 2;
    case DXIL_SEM_CULL_DISTANCE:
        return 3;
    case DXIL_SEM_RENDER_TARGET_ARRAY_INDEX:
        return 4;
    case DXIL_SEM_VIEWPORT_ARRAY_INDEX:
        return 5;
    case DXIL_SEM_VERTEX_ID:
        return 6;
    case DXIL_SEM_PRIMITIVE_ID:
        return 7;
    case DXIL_SEM_INSTANCE_ID:
        return 8;
    case DXIL_SEM_IS_FRONT_FACE:
        return 9;
    case DXIL_SEM_SAMPLE_INDEX:
        return 10;
    case DXIL_SEM_BARYCENTRICS:
        return 23;
    case DXIL_SEM_SHADING_RATE:
        return 24;
    case DXIL_SEM_CULL_PRIMITIVE:
        return 25;
    case DXIL_SEM_TARGET:
        return 64;
    case DXIL_SEM_DEPTH:
        return 65;
    case DXIL_SEM_COVERAGE:
        return 66;
    case DXIL_SEM_DEPTH_GREATER_EQUAL:
        return 67;
    case DXIL_SEM_DEPTH_LESS_EQUAL:
        return 68;
    case DXIL_SEM_STENCIL_REF:
        return 69;
    case DXIL_SEM_INNER_COVERAGE:
        return 70;
    default:
        return 0;
    }
}

// DxilProgramSigCompType of a component type.
static u32 signature_component_type(DxilComponentType t) {
    switch (t) {
    case DXIL_COMP_I1:
    case DXIL_COMP_U32:
        return 1;
    case DXIL_COMP_I32:
        return 2;
    case DXIL_COMP_F32:
    case DXIL_COMP_SNORM_F32:
    case DXIL_COMP_UNORM_F32:
        return 3;
    case DXIL_COMP_U16:
        return 4;
    case DXIL_COMP_I16:
        return 5;
    case DXIL_COMP_F16:
    case DXIL_COMP_SNORM_F16:
    case DXIL_COMP_UNORM_F16:
        return 6;
    case DXIL_COMP_U64:
        return 7;
    case DXIL_COMP_I64:
        return 8;
    case DXIL_COMP_F64:
    case DXIL_COMP_SNORM_F64:
    case DXIL_COMP_UNORM_F64:
        return 9;
    default:
        return 0;
    }
}

// DxilProgramSigMinPrecision: only 16-bit types under minimum precision (no native 16-bit) have one.
static u32 min_precision(DxilComponentType t, bool native_16bit) {
    if (native_16bit)
        return 0;
    switch (t) {
    case DXIL_COMP_F16:
        return 1;
    case DXIL_COMP_I16:
        return 4;
    case DXIL_COMP_U16:
        return 5;
    default:
        return 0;
    }
}

static bool allocated(const DxilSigElement& e) {
    return e.start_row != DXIL_SIG_UNALLOCATED;
}

// Unallocated elements have start column 0 (dxil_shader_metadata checks it), so the shifts hold for them.
static u8 cols_mask(const DxilSigElement& e) {
    return (u8)(((1u << e.cols) - 1) << e.start_col);
}

static u8 used_mask(const DxilSigElement& e) {
    if (e.used_mask == DXIL_SIG_USED_NONE)
        return 0;
    u8 used = e.used_mask ? e.used_mask : (u8)((1u << e.cols) - 1);
    return (u8)(used << e.start_col);
}

static u32 element_rows(const DxilSigElement& e) {
    return e.rows ? e.rows : 1;
}

// The register of an element row; unallocated elements have none (~0u, sorted last).
static u32 element_register(const DxilSigElement& e, u32 row) {
    return allocated(e) ? e.start_row + row : 0xFFFFFFFFu;
}

// Rows the signature occupies (what PSV0 calls its vectors).
static u32 signature_vectors(const DxilSignature& s) {
    u32 n = 0;
    for (u32 i = 0; i < s.count; i++) {
        if (!allocated(s.elements[i]))
            continue;
        u32 end = s.elements[i].start_row + element_rows(s.elements[i]);
        n = end > n ? end : n;
    }
    return n;
}

// ISG1/OSG1/PSG1: one 32-byte entry per row, sorted by register, then the de-duplicated names in order of
// first use, padded to 4 bytes. The validator compares these parts byte for byte with its own, so rows
// sharing a register sort like DXC's: by name offset (first use, not alphabetical), ties keep element
// order (DXC's std::sort over small arrays is an insertion sort).
static bool write_signature(DxilBytes* out, const DxilSignature& s, bool output, bool native_16bit) {
    struct Row {
        const DxilSigElement* e;
        u32 row;
    };
    Row rows[128];
    u32 count = 0;
    for (u32 i = 0; i < s.count; i++)
        for (u32 r = 0; r < element_rows(s.elements[i]); r++) {
            if (count == ARRAY_COUNT(rows))
                return false;
            rows[count++] = {&s.elements[i], r};
        }
    // Name offsets relative to the string table, in element order.
    u32 name_offset[64];
    bool first_use[64];
    u32 strings = 0;
    for (u32 i = 0; i < s.count; i++) {
        first_use[i] = true;
        name_offset[i] = strings;
        for (u32 k = 0; k < i && first_use[i]; k++)
            if (strcmp(s.elements[k].name, s.elements[i].name) == 0) {
                name_offset[i] = name_offset[k];
                first_use[i] = false;
            }
        if (first_use[i])
            strings += (u32)strlen(s.elements[i].name) + 1;
    }
    // Insertion sort by register, then name offset.
    for (u32 i = 1; i < count; i++) {
        Row r = rows[i];
        u32 reg = element_register(*r.e, r.row);
        u32 name = name_offset[r.e - s.elements];
        u32 j = i;
        while (j > 0) {
            const Row& p = rows[j - 1];
            u32 preg = element_register(*p.e, p.row);
            if (preg < reg || (preg == reg && name_offset[p.e - s.elements] <= name))
                break;
            rows[j] = rows[j - 1];
            j--;
        }
        rows[j] = r;
    }
    u32 table = 8 + count * 32;
    out->put_u32(count);
    out->put_u32(8);
    for (u32 i = 0; i < count; i++) {
        const DxilSigElement& e = *rows[i].e;
        u32 index = (u32)(rows[i].e - s.elements);
        u8 mask = cols_mask(e);
        u8 used = used_mask(e);
        out->put_u32(0); // stream
        out->put_u32(table + name_offset[index]);
        out->put_u32(e.semantic_index + rows[i].row);
        out->put_u32(system_value(e.kind));
        out->put_u32(signature_component_type(e.component_type));
        out->put_u32(element_register(e, rows[i].row));
        out->put_u8(mask);
        out->put_u8(output ? (u8)(~used & 0xF) : used); // never-writes (outputs) / always-reads (inputs)
        out->put_u8(0);
        out->put_u8(0);
        out->put_u32(min_precision(e.component_type, native_16bit));
    }
    // Names in offset order: element order already gives increasing offsets for first uses.
    for (u32 i = 0; i < s.count; i++)
        if (first_use[i])
            out->append(s.elements[i].name, (u32)strlen(s.elements[i].name) + 1);
    out->zeros(ALIGN_UP(strings, 4) - strings);
    return true;
}

// --- PSV0 --------------------------------------------------------------------------------------------------

// PSVResourceType of a root-bound resource.
static u32 psv_resource_type(const DxilResource& r) {
    switch (r.resource_class) {
    case DXIL_CLASS_SAMPLER:
        return 1;
    case DXIL_CLASS_CBV:
        return 2;
    case DXIL_CLASS_SRV:
        if (r.kind == DXIL_KIND_RAW_BUFFER || r.kind == DXIL_KIND_RT_ACCELERATION_STRUCTURE)
            return 4;
        return r.kind == DXIL_KIND_STRUCTURED_BUFFER ? 5 : 3;
    default:
        if (r.kind == DXIL_KIND_RAW_BUFFER)
            return 7;
        if (r.kind == DXIL_KIND_STRUCTURED_BUFFER)
            return r.has_counter ? 9 : 8;
        return 6;
    }
}

struct StringTable {
    char data[1024];
    u32 size;

    // Offset of `s` in the table, adding it if new; ~0u if full.
    u32 add(const char* s) {
        u32 len = (u32)strlen(s);
        for (u32 at = 0; at + len < size; at += (u32)strlen(data + at) + 1)
            if (strcmp(data + at, s) == 0)
                return at;
        if (size + len + 1 > sizeof(data))
            return ~0u;
        memcpy(data + size, s, len + 1);
        size += len + 1;
        return size - len - 1;
    }
};

struct IndexTable {
    u32 data[256];
    u32 count;

    // Offset of the run `first, first + 1, ...` of `rows` indices, adding it if new; ~0u if full.
    u32 add(u32 first, u32 rows) {
        for (u32 at = 0; at + rows <= count; at++) {
            bool match = true;
            for (u32 r = 0; r < rows && match; r++)
                match = data[at + r] == first + r;
            if (match)
                return at;
        }
        if (count + rows > ARRAY_COUNT(data))
            return ~0u;
        for (u32 r = 0; r < rows; r++)
            data[count + r] = first + r;
        count += rows;
        return count - rows;
    }
};

static bool write_psv(DxilBytes* out, const DxilShaderDesc& d, u32 groupshared_bytes, char* error,
                      u32 error_size) {
    const char* entry = d.entry_name ? d.entry_name : "main";
    StringTable strings;
    strings.size = 1;
    strings.data[0] = 0; // offset 0: the empty name of system values
    IndexTable indices;
    indices.count = 0;

    // PSVRuntimeInfo0..3 (52 bytes).
    u8 info[52];
    memset(info, 0, sizeof(info));
    switch (d.kind) {
    case DXIL_SHADER_VERTEX:
        for (u32 i = 0; i < d.outputs.count; i++)
            if (d.outputs.elements[i].kind == DXIL_SEM_POSITION)
                info[0] = 1; // OutputPositionPresent
        break;
    case DXIL_SHADER_PIXEL:
        for (u32 i = 0; i < d.outputs.count; i++) {
            DxilSemanticKind k = d.outputs.elements[i].kind;
            if (k == DXIL_SEM_DEPTH || k == DXIL_SEM_DEPTH_LESS_EQUAL || k == DXIL_SEM_DEPTH_GREATER_EQUAL)
                info[0] = 1; // DepthOutput
        }
        for (u32 i = 0; i < d.inputs.count; i++) {
            const DxilSigElement& e = d.inputs.elements[i];
            if (e.kind == DXIL_SEM_SAMPLE_INDEX || e.interpolation == DXIL_INTERP_LINEAR_SAMPLE ||
                e.interpolation == DXIL_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE)
                info[1] = 1; // SampleFrequency
        }
        break;
    case DXIL_SHADER_GEOMETRY: {
        const u32 streams = 1;
        memcpy(info + 0, &d.gs_input_primitive, 4);
        memcpy(info + 4, &d.gs_output_topology, 4);
        memcpy(info + 8, &streams, 4);
        for (u32 i = 0; i < d.outputs.count; i++)
            if (d.outputs.elements[i].kind == DXIL_SEM_POSITION)
                info[12] = 1; // OutputPositionPresent
        break;
    }
    case DXIL_SHADER_MESH: {
        memcpy(info + 0, &groupshared_bytes, 4);
        // +4: groupshared bytes dependent on the view id (no view instancing)
        memcpy(info + 8, &d.payload_bytes, 4);
        u16 v = (u16)d.max_vertices, p = (u16)d.max_primitives;
        memcpy(info + 12, &v, 2);
        memcpy(info + 14, &p, 2);
        break;
    }
    case DXIL_SHADER_AMPLIFICATION:
        memcpy(info + 0, &d.payload_bytes, 4);
        break;
    case DXIL_SHADER_COMPUTE:
        break;
    default:
        snprintf(error, error_size, "PSV0 for shader kind %u is not supported", d.kind);
        return false;
    }
    u32 min_wave = d.wave_size, max_wave = d.wave_size ? d.wave_size : 0xFFFFFFFFu;
    memcpy(info + 16, &min_wave, 4);
    memcpy(info + 20, &max_wave, 4);
    // PSVRuntimeInfo1 at 24.
    u32 in_vectors = signature_vectors(d.inputs);
    u32 out_vectors = signature_vectors(d.outputs);
    u32 prim_vectors = signature_vectors(d.primitives);
    info[24] = d.kind;
    info[25] = 0; // UsesViewID
    if (d.kind == DXIL_SHADER_MESH) {
        info[26] = (u8)prim_vectors;
        info[27] = (u8)d.mesh_topology;
    } else if (d.kind == DXIL_SHADER_GEOMETRY) {
        u16 v = (u16)d.max_vertices;
        memcpy(info + 26, &v, 2);
    }
    info[28] = (u8)d.inputs.count;
    info[29] = (u8)d.outputs.count;
    info[30] = (u8)d.primitives.count;
    info[31] = (u8)in_vectors;
    info[32] = (u8)out_vectors; // SigOutputVectors[0]; streams 1-3 only exist for geometry shaders
    // PSVRuntimeInfo2 at 36: thread counts.
    if (d.kind == DXIL_SHADER_COMPUTE || d.kind == DXIL_SHADER_MESH || d.kind == DXIL_SHADER_AMPLIFICATION)
        memcpy(info + 36, d.numthreads, 12);
    // PSVRuntimeInfo3 at 48: entry name.
    u32 entry_offset = strings.add(entry);

    out->put_u32(sizeof(info));
    out->append(info, sizeof(info) - 4);
    out->put_u32(entry_offset);

    // Root-bound resources, in the validator's order: CBVs, samplers, SRVs, UAVs.
    out->put_u32(d.resource_count);
    if (d.resource_count) {
        out->put_u32(24); // PSVResourceBindInfo1
        static const DxilResourceClass k_order[4] = {DXIL_CLASS_CBV, DXIL_CLASS_SAMPLER, DXIL_CLASS_SRV,
                                                     DXIL_CLASS_UAV};
        for (u32 c = 0; c < 4; c++)
            for (u32 i = 0; i < d.resource_count; i++) {
                const DxilResource& r = d.resources[i];
                if (r.resource_class != k_order[c])
                    continue;
                out->put_u32(psv_resource_type(r));
                out->put_u32(r.space);
                out->put_u32(r.lower_bound);
                out->put_u32(r.count == 0xFFFFFFFFu ? 0xFFFFFFFFu : r.lower_bound + r.count - 1);
                out->put_u32(r.kind);
                out->put_u32(0); // flags (64-bit atomics)
            }
    }

    // Signature elements need the string and index tables first; build the 16-byte records aside.
    const DxilSignature* sigs[3] = {&d.inputs, &d.outputs, &d.primitives};
    u8 records[192 * 16];
    u32 record_count = 0;
    for (u32 s = 0; s < 3; s++)
        for (u32 i = 0; i < sigs[s]->count; i++) {
            const DxilSigElement& e = sigs[s]->elements[i];
            if (record_count == 192) {
                snprintf(error, error_size, "too many signature elements");
                return false;
            }
            u32 name = e.kind == DXIL_SEM_ARBITRARY ? strings.add(e.name) : 0;
            u32 index = indices.add(e.semantic_index, element_rows(e));
            if (name == ~0u || index == ~0u) {
                snprintf(error, error_size, "PSV0 string or semantic index table full");
                return false;
            }
            u8* p = records + record_count * 16;
            memcpy(p, &name, 4);
            memcpy(p + 4, &index, 4);
            p[8] = (u8)element_rows(e);
            p[9] = allocated(e) ? e.start_row : 0;
            p[10] = (u8)(allocated(e) ? e.cols | e.start_col << 4 | 1 << 6 : e.cols); // bit 6: allocated
            p[11] = e.kind;
            p[12] = (u8)signature_component_type(e.component_type);
            p[13] = e.interpolation;
            p[14] = 0; // dynamic index mask, stream
            p[15] = 0;
            record_count++;
        }
    u32 table_size = ALIGN_UP(strings.size, 4);
    out->put_u32(table_size);
    out->append(strings.data, strings.size);
    out->zeros(table_size - strings.size);
    out->put_u32(indices.count);
    out->append(indices.data, indices.count * 4);
    if (record_count) {
        out->put_u32(16);
        out->append(records, record_count * 16);
    }
    // Input -> output dependency table (all zero without dx.viewIdState, which the validator accepts):
    // one bit per output component for every input component. Mesh shaders have none.
    if (d.kind != DXIL_SHADER_MESH && in_vectors && out_vectors) {
        u32 dwords = ((out_vectors + 7) >> 3) * in_vectors * 4;
        out->zeros(dwords * 4);
    }
    return true;
}

// --- container
// -----------------------------------------------------------------------------------------------

static u32 fourcc(const char* s) {
    return (u32)(u8)s[0] | (u32)(u8)s[1] << 8 | (u32)(u8)s[2] << 16 | (u32)(u8)s[3] << 24;
}

bool dxil_write_container(const DxilShaderDesc& d, const u8* bitcode, u32 bitcode_size, u32 groupshared_bytes,
                          DxilHashMode hash, DxilBytes* out, char* error, u32 error_size) {
    if (d.inputs.count > 64 || d.outputs.count > 64 || d.primitives.count > 64) {
        snprintf(error, error_size, "more than 64 signature elements");
        return false;
    }
    bool native_16bit = (d.flags & DXIL_FLAG_NATIVE_LOW_PRECISION) != 0;
    // Parts are built one after another into `parts`; part_start/part_size remember where.
    DxilBytes parts;
    u32 part_code[6], part_start[6], part_size[6];
    u32 part_count = 0;
    const char* why = nullptr;
    for (u32 p = 0; p < 6 && !why; p++) {
        u32 code;
        switch (p) {
        case 0:
            code = fourcc("SFI0");
            break;
        case 1:
            code = fourcc("ISG1");
            break;
        case 2:
            code = fourcc("OSG1");
            break;
        case 3:
            if (d.primitives.count == 0)
                continue;
            code = fourcc("PSG1");
            break;
        case 4:
            code = fourcc("PSV0");
            break;
        default:
            code = fourcc("DXIL");
            break;
        }
        part_code[part_count] = code;
        part_start[part_count] = parts.size;
        switch (p) {
        case 0:
            parts.put_u64(dxil_feature_info(d.flags));
            break;
        case 1:
            if (!write_signature(&parts, d.inputs, false, native_16bit))
                why = "input signature too large";
            break;
        case 2:
            if (!write_signature(&parts, d.outputs, true, native_16bit))
                why = "output signature too large";
            break;
        case 3:
            if (!write_signature(&parts, d.primitives, true, native_16bit))
                why = "primitive signature too large";
            break;
        case 4:
            if (!write_psv(&parts, d, groupshared_bytes, error, error_size))
                why = "";
            break;
        default: {
            u32 padded = ALIGN_UP(bitcode_size, 4);
            parts.put_u32((u32)d.kind << 16 | 6 << 4 | d.sm_minor); // program version
            parts.put_u32((24 + padded) / 4);                       // size in dwords, header included
            parts.put_u32(fourcc("DXIL"));
            parts.put_u32(1 << 8 | d.sm_minor); // DXIL version 1.x for shader model 6.x
            parts.put_u32(16);                  // bitcode offset from the 'DXIL' magic
            parts.put_u32(bitcode_size);
            parts.append(bitcode, bitcode_size);
            parts.zeros(padded - bitcode_size);
            break;
        }
        }
        part_size[part_count] = parts.size - part_start[part_count];
        part_count++;
    }
    if (why) {
        if (why[0])
            snprintf(error, error_size, "%s", why);
        parts.release();
        return false;
    }
    if (parts.failed) {
        snprintf(error, error_size, "out of memory");
        parts.release();
        return false;
    }

    u32 header = 32 + part_count * 4;
    u32 total = header + part_count * 8 + parts.size;
    u32 base = out->size;
    out->append("DXBC", 4);
    out->zeros(16);  // digest, below
    out->put_u32(1); // version 1.0 (two u16)
    out->put_u32(total);
    out->put_u32(part_count);
    u32 offset = header;
    for (u32 i = 0; i < part_count; i++) {
        out->put_u32(offset);
        offset += 8 + part_size[i];
    }
    for (u32 i = 0; i < part_count; i++) {
        out->put_u32(part_code[i]);
        out->put_u32(part_size[i]);
        out->append(parts.data + part_start[i], part_size[i]);
    }
    parts.release();
    if (out->failed) {
        snprintf(error, error_size, "out of memory");
        return false;
    }
    u8* digest = out->data + base + 4;
    if (hash == DXIL_HASH_RETAIL)
        dxil_hash_retail(out->data + base + 20, total - 20, digest);
    else
        memset(digest, 0x01, 16);
    return true;
}

bool dxil_container_part(const u8* c, u32 size, const char* name, const u8** part, u32* part_size) {
    // "DXBC", digest, version, total size, part count, part offsets; parts are fourcc, size, data.
    if (size < 32 || memcmp(c, "DXBC", 4) != 0)
        return false;
    u32 count;
    memcpy(&count, c + 28, 4);
    if (count > (size - 32) / 4)
        return false;
    for (u32 i = 0; i < count; i++) {
        u32 at;
        memcpy(&at, c + 32 + i * 4, 4);
        if (at > size - 8)
            return false;
        u32 n;
        memcpy(&n, c + at + 4, 4);
        if (n > size - at - 8)
            return false;
        if (memcmp(c + at, name, 4) == 0) {
            *part = c + at + 8;
            *part_size = n;
            return true;
        }
    }
    return false;
}

bool dxil_build_shader(DxilModule* m, DxilValue entry, const DxilShaderDesc& desc, DxilHashMode hash,
                       DxilBytes* out, char* error, u32 error_size) {
    DxilBytes bitcode;
    bool ok = dxil_shader_metadata(m, entry, desc) && dxil_module_write(m, &bitcode);
    if (!ok)
        snprintf(error, error_size, "%s",
                 dxil_module_error(m) ? dxil_module_error(m) : "module write failed");
    else
        ok = dxil_write_container(desc, bitcode.data, bitcode.size, dxil_groupshared_bytes(m), hash, out,
                                  error, error_size);
    bitcode.release();
    return ok;
}
