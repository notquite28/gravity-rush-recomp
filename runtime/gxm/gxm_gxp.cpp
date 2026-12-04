/* gxm_gxp.cpp - GXP program header parsing, parameter queries support, shader (SPIR-V) module loading. */
#include "gxm_internal.h"
#ifndef GR_ANDROID_BOOTSTRAP
#include <sys/stat.h>

#ifndef GXM_DEFAULT_SHADER_DIR
#define GXM_DEFAULT_SHADER_DIR "shadertool/out"
#endif
#endif

static_assert(sizeof(GxpHeader) == 156, "GXP header layout");
static_assert(sizeof(GxpParam) == 16, "GXP param layout");
static_assert(offsetof(GxpHeader, parameters_offset) == 40, "GXP header layout");

bool gxp_valid(const uint8_t *p) { return p && memcmp(p, "GXP", 4) == 0; }

uint64_t gxp_hash(const uint8_t *p, uint32_t size) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < size; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}

const GxpParam *gxp_param(const GxpHeader *h, uint32_t i) {
    if (!h->parameters_offset || i >= h->parameter_count) return nullptr;
    const uint8_t *base = (const uint8_t *)&h->parameters_offset + h->parameters_offset;
    return (const GxpParam *)base + i;
}

#ifndef GR_ANDROID_BOOTSTRAP
static bool file_exists(const std::string &p) { struct stat st; return stat(p.c_str(), &st) == 0; }
#endif

const char *vk_shader_dir() {
#ifdef GR_ANDROID_BOOTSTRAP
    return getenv("GR_SHADER_DIR");  // Set to the prepared cache after reading launcher settings.
#else
    static std::string dir;
    if (!dir.empty()) return dir.c_str();
    const char *e = getenv("GR_SHADER_DIR");
    std::vector<std::string> cands;
    if (e && *e) cands.push_back(e);
    cands.push_back(GXM_DEFAULT_SHADER_DIR);
    const char *dr = plat_data_root();
    if (dr) cands.push_back(std::string(dr) + "/shaders");
    for (auto &c : cands) if (file_exists(c)) { dir = c; return dir.c_str(); }
    dir = cands[0];
    return dir.c_str();
#endif
}

static bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    size_t r = n ? fread(out.data(), 1, (size_t)n, f) : 0;
    fclose(f);
    return r == (size_t)n;
}

static std::unordered_map<uint64_t, Program *> s_programs;   /* key: hash ^ guest addr mix */
static uint32_t s_program_ids = 1;

Program *gxp_register(uint32_t guest_addr) {
    const uint8_t *p = H(guest_addr);
    if (!gxp_valid(p)) return nullptr;
    const GxpHeader *h = (const GxpHeader *)p;
    uint64_t key = ((uint64_t)guest_addr << 32) ^ h->size ^ (uint64_t)h->binary_guid * 0x9E3779B97F4A7C15ull;
    auto it = s_programs.find(key);
    if (it != s_programs.end()) return it->second;

    Program *pr = new Program();
    pr->guest = guest_addr; pr->hdr = h; pr->fragment = (h->program_flags & 1) != 0; pr->size = h->size;
    pr->id = s_program_ids++;
    pr->hash = gxp_hash(p, h->size);

    for (uint32_t i = 0; i < h->parameter_count; i++) {
        const GxpParam *pa = gxp_param(h, i);
        if (!pa) break;
        if (pa->category() == GXM_PARAM_ATTRIBUTE) {
            AttrInfo a; a.resource_index = pa->resource_index; a.comps = pa->comps(); a.ptype = pa->type();
            a.semantic = pa->semantic; a.sem_index = pa->semantic_index; a.array_size = pa->array_size; a.name = pa->name(); a.location = 0;
            pr->attrs.push_back(a);
        } else if (pa->category() == GXM_PARAM_SAMPLER) {
            if (pa->resource_index < 16) {
                pr->tex_used |= 1u << pa->resource_index;
                if ((pa->semantic_index >> 4) & 1) pr->cube_mask |= 1u << pa->resource_index;
            }
        }
    }
    std::stable_sort(pr->attrs.begin(), pr->attrs.end(), [](const AttrInfo &a, const AttrInfo &b) { return a.resource_index < b.resource_index; });
    { uint32_t loc = 0; for (auto &a : pr->attrs) { a.location = loc; loc += a.array_size > 1 ? a.array_size : 1; } }
    pr->default_words = h->default_uniform_buffer_count;
    if (h->container_count && h->container_offset) {
        const GxpContainer *ct = (const GxpContainer *)((const uint8_t *)&h->container_offset + h->container_offset);
        for (uint32_t i = 0; i < h->container_count; i++)
            if (ct[i].container_index < 16) pr->ub_words[ct[i].container_index] = ct[i].size_in_f32;
    }
    if (pr->fragment && h->varyings_offset) {   /* anonymous textures (symbols stripped) */
        const uint8_t *vb = (const uint8_t *)&h->varyings_offset + h->varyings_offset;
        uint16_t count; memcpy(&count, vb + 12, 2);
        uint32_t desc_off; memcpy(&desc_off, vb + 16, 4);
        if (desc_off && count < 64) {
            const uint32_t *d = (const uint32_t *)(vb + 16 + desc_off);
            for (uint16_t i = 0; i < count; i++) {
                uint32_t info = d[i * 4], res = d[i * 4 + 1];
                if ((info & 0x40F) != 0xF && res < 16) pr->tex_used |= 1u << res;
            }
        }
    }

    /* SPIR-V module */
    char name[64]; snprintf(name, sizeof name, "%016llx", (unsigned long long)pr->hash);
    std::string path = std::string(vk_shader_dir()) + "/" + name + ".spv";
    std::vector<uint8_t> spv; GXM_LOGD("loading %s", path.c_str());
    if (read_file(path, spv) && spv.size() >= 20 && (spv.size() & 3) == 0) {
        pr->module = vk_create_shader((const uint32_t *)spv.data(), spv.size());
    }
    {   /* reflection sidecar: fb_fetch (fragment) and the exact size of memory-read uniform buffers (skinning palettes etc., both stages) */
        std::vector<uint8_t> js;
        if (read_file(std::string(vk_shader_dir()) + "/" + name + ".json", js)) {
            std::string t((const char *)js.data(), js.size());
            if (pr->fragment) {
                size_t k = t.find("\"fb_fetch\"");
                if (k != std::string::npos) { size_t v = t.find_first_not_of(" :	", k + 10); pr->fb_fetch = (v != std::string::npos && t.compare(v, 4, "true") == 0); }
            }
            size_t k = t.find("\"uniform_buffers\"");
            if (k != std::string::npos) {
                pr->ub_json = true;
                size_t end = t.find(']', k);
                for (size_t o = t.find('{', k); o != std::string::npos && o < end; o = t.find('{', o + 1)) {
                    size_t c = t.find('}', o); if (c == std::string::npos) break;
                    std::string ob = t.substr(o, c - o);
                    auto num = [&](const char *key, long dflt) { size_t q = ob.find(key); if (q == std::string::npos) return dflt; q = ob.find(':', q); return q == std::string::npos ? dflt : atol(ob.c_str() + q + 1); };
                    long idx = num("\"index\"", -1), words = num("\"words\"", 0); if (idx >= 0 && idx < 16) pr->ub_listed |= 1u << idx; bool mr = ob.find("\"memory_read\": true") != std::string::npos;
                    if (mr && idx >= 0 && idx < 16 && words > 0 && words <= 4096) pr->ub_mem_words[idx] = (uint32_t)words;
                    { long uw = num("\"used_words\"", 0); if (!mr && idx >= 0 && idx < 16 && uw > 0 && uw <= 16384) pr->ub_used[idx] = (uint32_t)uw; }
                    o = c;
                }
            }
        } else if (pr->fragment) pr->fb_fetch = (h->program_flags & (1u << 7)) != 0;   /* FRAGCOLOR_USED */
    }
    if (!pr->module) {
        pr->fallback = true;
        GXM_LOGW("missing shader %s (%s, %u params, %u instrs) at 0x%08x", name, pr->fragment ? "fragment" : "vertex", h->parameter_count,
                 h->primary_program_instr_count, guest_addr);
        const char *dr = plat_data_root();
        if (dr) {
            std::string lp = std::string(dr) + "/missing_shaders.txt";
            FILE *f = fopen(lp.c_str(), "a");
            if (f) { fprintf(f, "%s %s\n", name, pr->fragment ? "fragment" : "vertex"); fclose(f); }
        }
    } else {
        GXM_LOGD("shader %s (%s) loaded", name, pr->fragment ? "fragment" : "vertex");
    }
    s_programs[key] = pr;
    return pr;
}
