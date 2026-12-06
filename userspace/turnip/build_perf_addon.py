#!/usr/bin/env python3
import difflib, hashlib, json, os, re, shlex, shutil, struct, subprocess, zlib
from pathlib import Path

OUT = Path("/Volumes/data/nt01-kit/lanes/gpu-allscene-120hz/mac/turnip-build")
BASE_DIR = Path("/Volumes/data/nt01-kit/lanes/gpu-144hz-r14/mac/turnip-build")
ROOT = Path(os.environ.get("VELO_CORE_ROOT", "./core"))
KIMI = Path(os.environ.get("VELO_STAGE_CORE", "./stage/core"))
BUILD = ROOT / "build/mesa-tu-ios27"
SRC_DIR = ROOT / ".cache/mesa-work/src/freedreno/vulkan"

OUT.mkdir(parents=True, exist_ok=True)
for asset in ("base.gpuaddon", "base.trustcache"):
    if not (OUT / asset).exists():
        shutil.copy2(BASE_DIR / asset, OUT / asset)

# 1. Copy sources cleanly into OUT
sources = {}
patched = {}
for name in ("tu_knl_darwin.cc", "tu_device.cc", "tu_cmd_buffer.cc", "tu_frame_diagnostic.h"):
    src_text = (SRC_DIR / name).read_text()
    (OUT / (name + ".orig")).write_text(src_text)
    sources[name] = src_text
    patched[name] = src_text

# 2a. Adreno 750 chip_id + lazy BOs enabled for tum=d + 512 MiB / 60s BO cache
knl = patched["tu_knl_darwin.cc"]
needle_chip = "      device->dev_id.gpu_id = 740;"
assert knl.count(needle_chip) == 1
knl = knl.replace(needle_chip, needle_chip + "\n   else if (info->chip_id == 0x43051401)\n      device->dev_id.gpu_id = 750;")

needle_ttl = """   for (unsigned i = retire->cache_count; i-- > 0;)
      if (now - retire->cache[i].freed_s > 1)
         darwin_cache_evict(dev, retire, i);"""
assert knl.count(needle_ttl) == 1
knl = knl.replace(needle_ttl, """   for (unsigned i = retire->cache_count; i-- > 0;)
      if (now - retire->cache[i].freed_s > 60)
         darwin_cache_evict(dev, retire, i);
   while (retire->cache_bytes > (512ULL << 20) && retire->cache_count > 0) {
      unsigned oldest = 0;
      for (unsigned i = 1; i < retire->cache_count; ++i)
         if (retire->cache[i].stamp < retire->cache[oldest].stamp)
            oldest = i;
      if (darwin_cache_evict(dev, retire, oldest) != VK_SUCCESS)
         break;
   }""")

needle_mp = "DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,"
assert knl.count(needle_mp) == 1
knl = knl.replace(needle_mp, "DISPATCH_MEMORYPRESSURE_CRITICAL,", 1)

needle_hdr = "#include <unistd.h>"
assert knl.count(needle_hdr) == 1
knl = knl.replace(needle_hdr, needle_hdr + '\n#include <dlfcn.h>\n#include <sys/sysctl.h>\n#include <os/log.h>\nextern "C" void nt01_ntcb_on_darwin_submit(void);', 1)

triple_fn = """
extern "C" bool nt01_boot_arg_set(const char *arg);
extern "C" bool
nt01_boot_arg_set(const char *arg)
{
   char args[1100] = {};
   size_t size = sizeof(args) - 1;
   if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0) != 0)
      return false;
   const size_t n = strlen(arg);
   for (const char *p = args; (p = strstr(p, arg)); p += n) {
      if ((p == args || p[-1] == ' ') && (!p[n] || p[n] == ' '))
         return true;
   }
   return false;
}

extern "C" char gNt01CaOptInfo[116];
char gNt01CaOptInfo[116] = {};

__attribute__((constructor)) static void
nt01_triple_buffer_from_boot_args(void)
{
   const char *prog = getprogname();
   if (!prog || (strcmp(prog, "backboardd") && strcmp(prog, "WindowServer")))
      return;
   if (!nt01_boot_arg_set("ca-triple-buffer=1"))
      return;
   setenv("CA_FORCE_TRIPLE_BUFFERED_LATENCY", "1", 1);
   auto setOption = reinterpret_cast<void (*)(unsigned, bool)>(dlsym(RTLD_DEFAULT, "CASetDebugOption"));
   auto optionName = reinterpret_cast<const char *(*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"));
   unsigned index = ~0u, count = 0;
   for (unsigned i = 0; optionName && i < 1024; ++i) {
      const char *name = optionName(i);
      if (!name) break;
      ++count;
      if (!strcmp(name, "CA_FORCE_TRIPLE_BUFFERED_LATENCY")) { index = i; break; }
   }
   const bool set = setOption && index != ~0u;
   if (set) setOption(index, true);
   snprintf(gNt01CaOptInfo, sizeof(gNt01CaOptInfo), "CA_OPT set=%d idx=%u total=%u fn=%d/%d prog=%s",
            (int)set, index, count, setOption != nullptr, optionName != nullptr, prog);
   os_log(OS_LOG_DEFAULT, "TurnipNT01: %{public}s", gNt01CaOptInfo);
}
"""

# Keep lazy BOs enabled for tum=d so MTLStorageModeMemoryless Liquid Glass / MSAA attachments stay in 3 MiB GMEM SRAM!
needle_lazy = "   device->has_lazy_bos = true;"
assert knl.count(needle_lazy) == 1
knl = knl.replace(needle_lazy, "   device->has_lazy_bos = (tu_sheng_render_mode() != 's');")

n1 = "   bool read_only;\n};"
assert knl.count(n1) == 1
knl = knl.replace(n1, "   bool read_only, high_va;\n};", 1)

n2 = "   retire->cache[retire->cache_count++] = {bo->handle, bo->iova, bo->size, ++retire->cache_stamp,\n                                           (uint64_t)(os_time_get_nano() / 1000000000), bo->mapping, bo->token, bo->read_only};"
assert knl.count(n2) == 1
knl = knl.replace(n2, "   const bool is_high = bo->iova >= dev->physical_device->va_start + dev->physical_device->va_size / 2;\n   retire->cache[retire->cache_count++] = {bo->handle, bo->iova, bo->size, ++retire->cache_stamp,\n                                           (uint64_t)(os_time_get_nano() / 1000000000), bo->mapping, bo->token, bo->read_only, is_high};", 1)

n3 = "darwin_cache_get(struct darwin_retire_state *retire, uint64_t size, bool read_only, bool need_mapping, struct darwin_cached_bo *out)"
assert knl.count(n3) == 1
knl = knl.replace(n3, "darwin_cache_get(struct darwin_retire_state *retire, uint64_t size, bool read_only, bool high_va, bool need_mapping, struct darwin_cached_bo *out)", 1)

n4 = "if (e->size >= size && e->size - size <= size / 4 && e->read_only == read_only && (!need_mapping || e->mapping) &&"
assert knl.count(n4) == 1
knl = knl.replace(n4, "if (e->size >= size && e->size - size <= size / 4 && e->read_only == read_only && e->high_va == high_va && (!need_mapping || e->mapping) &&", 1)

n5 = "   const bool cacheable = cache_enabled && !(flags & TU_BO_ALLOC_REPLAYABLE) && !lazy_vma;\n   const bool read_only = !!(flags & TU_BO_ALLOC_GPU_READ_ONLY);"
assert knl.count(n5) == 1
knl = knl.replace(n5, "   const bool cacheable = cache_enabled && !client_iova && !lazy_vma;\n   const bool read_only = !!(flags & TU_BO_ALLOC_GPU_READ_ONLY);\n   const bool high_va = !!(flags & TU_BO_ALLOC_REPLAYABLE);", 1)

n6 = "darwin_cache_get(retire, alloc_size, read_only, !!(flags & TU_BO_ALLOC_INTERNAL_RESOURCE), &hit)"
assert knl.count(n6) == 2
knl = knl.replace(n6, "darwin_cache_get(retire, alloc_size, read_only, high_va, !!(flags & TU_BO_ALLOC_INTERNAL_RESOURCE), &hit)")

knl = knl + triple_fn

needle_darwin_fence = "      p_atomic_set(&queue->fence, fence);"
assert knl.count(needle_darwin_fence) == 1
knl = knl.replace(
    needle_darwin_fence,
    "      p_atomic_set(&queue->fence, fence);\n      nt01_ntcb_on_darwin_submit();",
    1,
)

patched["tu_knl_darwin.cc"] = knl
(OUT / "tu_knl_darwin.cc").write_text(knl)

# 2b. Report 0x43050a01 in VkPhysicalDeviceProperties::deviceID so metal2vulkan enables DriverFact::DontCareStoreIsOneOfMetals on Adreno 750
dev_cc = patched["tu_device.cc"]
needle_dev_hdr = '#include "tu_device.h"'
assert dev_cc.count(needle_dev_hdr) == 1
dev_cc = dev_cc.replace(needle_dev_hdr, needle_dev_hdr + '\nextern "C" bool nt01_boot_arg_set(const char *arg);', 1)

needle_dev_id = "   props->deviceID = pdevice->dev_id.chip_id;"
assert dev_cc.count(needle_dev_id) == 1
dev_cc = dev_cc.replace(
    needle_dev_id,
    '   props->deviceID = (pdevice->dev_id.chip_id == 0x43051401 && !nt01_boot_arg_set("nt01-raw-devid=1")) ? 0x43050a01 : pdevice->dev_id.chip_id;',
    1,
)
patched["tu_device.cc"] = dev_cc
(OUT / "tu_device.cc").write_text(dev_cc)

# 2c. Render modes in tu_frame_diagnostic.h
diag = patched["tu_frame_diagnostic.h"]
needle_tum = "mode = at && (at[4] == 'g' || at[4] == 's' || at[4] == 'a') ? at[4] : 0;"
assert diag.count(needle_tum) == 1
diag = diag.replace(needle_tum, "mode = at && (at[4] == 'g' || at[4] == 's' || at[4] == 'a' || at[4] == 't' || at[4] == 'm' || at[4] == 'd' || at[4] == 'h') ? at[4] : 0;")
patched["tu_frame_diagnostic.h"] = diag
(OUT / "tu_frame_diagnostic.h").write_text(diag)

# 2d. tum=d (lazy + MSAA + multi-draw -> GMEM) + unbacked lazy GMEM zero-DRAM guard + DontCare/MSAA store elimination in tu_cmd_buffer.cc
cmd = patched["tu_cmd_buffer.cc"]
needle_render_mode = """template <chip CHIP>
static void
tu_set_render_mode(struct tu_cs *cs, tu_set_render_mode args)
{"""
assert cmd.count(needle_render_mode) == 1
cmd = cmd.replace(needle_render_mode, """static std::atomic<bool> gNt01AnyShaderUsedRt{false};

template <chip CHIP>
static void
tu_set_render_mode(struct tu_cs *cs, tu_set_render_mode args)
{
   if (args.shader_uses_rt)
      gNt01AnyShaderUsedRt.store(true, std::memory_order_relaxed);""", 1)

needle_rt_wa = """   if (CHIP == A7XX && (flushes & TU_CMD_FLAG_RTU_INVALIDATE) &&
       cmd_buffer->device->physical_device->info->props.has_rt_workaround)
      tu_emit_rt_workaround<CHIP>(cmd_buffer, cs);"""
assert cmd.count(needle_rt_wa) == 1
cmd = cmd.replace(needle_rt_wa, """   if (CHIP == A7XX && (flushes & TU_CMD_FLAG_RTU_INVALIDATE) &&
       cmd_buffer->device->physical_device->info->props.has_rt_workaround &&
       gNt01AnyShaderUsedRt.load(std::memory_order_relaxed))
      tu_emit_rt_workaround<CHIP>(cmd_buffer, cs);""", 1)

needle_sysmem_lrz_end = """   tu_lrz_sysmem_end<CHIP>(cmd, cs);

   /* Clear the resource list for any LRZ resources we emitted at the
    * beginning.
    */
   if (CHIP >= A7XX) {
      tu_cs_emit_pkt7(cs, CP_EVENT_WRITE7, 4);
      tu_cs_emit(cs, CP_EVENT_WRITE7_0_EVENT(DUMMY_EVENT) |
                     CP_EVENT_WRITE7_0_CLEAR_RENDER_RESOURCE |
                     CP_EVENT_WRITE7_0_WRITE_DST(EV_DST_ONCHIP) |
                     CP_EVENT_WRITE7_0_WRITE_SRC(EV_WRITE_USER_32B) |
                     CP_EVENT_WRITE7_0_WRITE_ENABLED);
      tu_cs_emit_qw(cs, TU_ONCHIP_CB_RESLIST_OVERFLOW);
      tu_cs_emit(cs, 0); /* value */
   }"""
assert cmd.count(needle_sysmem_lrz_end) == 1
cmd = cmd.replace(needle_sysmem_lrz_end, """   const bool nt01_has_ds_or_lrz =
      (cmd->state.subpass && cmd->state.subpass->depth_stencil_attachment.attachment != VK_ATTACHMENT_UNUSED) ||
      cmd->state.lrz.image_view != NULL || cmd->state.lrz.valid_at_start;
   if (nt01_has_ds_or_lrz) {
      tu_lrz_sysmem_end<CHIP>(cmd, cs);

      if (CHIP >= A7XX) {
         tu_cs_emit_pkt7(cs, CP_EVENT_WRITE7, 4);
         tu_cs_emit(cs, CP_EVENT_WRITE7_0_EVENT(DUMMY_EVENT) |
                        CP_EVENT_WRITE7_0_CLEAR_RENDER_RESOURCE |
                        CP_EVENT_WRITE7_0_WRITE_DST(EV_DST_ONCHIP) |
                        CP_EVENT_WRITE7_0_WRITE_SRC(EV_WRITE_USER_32B) |
                        CP_EVENT_WRITE7_0_WRITE_ENABLED);
         tu_cs_emit_qw(cs, TU_ONCHIP_CB_RESLIST_OVERFLOW);
         tu_cs_emit(cs, 0); /* value */
      }
   }""", 1)

needle_undef_bar = """         if (old_layout == VK_IMAGE_LAYOUT_UNDEFINED ||
             old_layout == VK_IMAGE_LAYOUT_ZERO_INITIALIZED_EXT) {"""
assert cmd.count(needle_undef_bar) == 1
cmd = cmd.replace(needle_undef_bar, """         if ((old_layout == VK_IMAGE_LAYOUT_UNDEFINED ||
              old_layout == VK_IMAGE_LAYOUT_ZERO_INITIALIZED_EXT) &&
             !(image->mem && image->mem->lazy && !image->mem->bo)) {""", 1)

needle_mode_fn = 'extern "C" __attribute__((visibility("default"))) void\ntu_sheng_set_thread_render_mode(char mode)\n{\n   tu_thread_render_mode = mode;\n}'
assert cmd.count(needle_mode_fn) == 1
discard_helpers = needle_mode_fn + """

#include <os/log.h>
extern "C" bool tu_nt01_maybe_boost_lowering_thread(void);
static thread_local bool tlsNt01LoweringBoostDone = false;
static std::atomic<uint64_t> tu_nt01_discard_hits{0};

static inline void
tu_nt01_note_begin_rendering(void)
{
   if (__builtin_expect(!tlsNt01LoweringBoostDone, 0))
      tlsNt01LoweringBoostDone = tu_nt01_maybe_boost_lowering_thread();
}

static void
tu_nt01_apply_final_store_discard(struct tu_cmd_buffer *cmd)
{
   uint32_t tag0 = 0;
   memcpy(&tag0, &cmd->vk.dynamic_graphics_state.cb.blend_constants[0], 4);
   if (__builtin_expect(tag0 != 0x3ed5a5a5u, 1))
      return;
   uint32_t raw1 = 0, raw2 = 0;
   memcpy(&raw1, &cmd->vk.dynamic_graphics_state.cb.blend_constants[1], 4);
   memcpy(&raw2, &cmd->vk.dynamic_graphics_state.cb.blend_constants[2], 4);
   cmd->vk.dynamic_graphics_state.cb.blend_constants[0] = 0.0f;
   cmd->vk.dynamic_graphics_state.cb.blend_constants[1] = 0.0f;
   cmd->vk.dynamic_graphics_state.cb.blend_constants[2] = 0.0f;
   const uint32_t flags = (raw1 & 0xffffu) | ((raw2 & 0xffffu) << 16);
   if (!flags || cmd->state.pass != &cmd->dynamic_pass || cmd->dynamic_pass.subpass_count != 1)
      return;
   struct tu_render_pass *pass = &cmd->dynamic_pass;
   const struct tu_subpass *subpass = &cmd->dynamic_subpasses[0];
   bool changed = false;
   for (uint32_t i = 0; i < subpass->color_count && i < 8; i++) {
      uint32_t a = subpass->color_attachments[i].attachment;
      if (a >= pass->user_attachment_count)
         continue;
      struct tu_render_pass_attachment *att = &pass->attachments[a];
      const bool dc = (flags & (1u << i)) != 0;
      const bool mr = (flags & (1u << (8 + i))) != 0 && att->will_be_resolved;
      if ((dc || mr) && att->store) {
         att->store = false;
         att->cond_store_allowed = (att->store || att->store_stencil) && !att->clear_mask;
         changed = true;
      }
   }
   uint32_t dsa = subpass->depth_stencil_attachment.attachment;
   if (dsa < pass->user_attachment_count) {
      struct tu_render_pass_attachment *att = &pass->attachments[dsa];
      const bool d_dis = ((flags & (1u << 16)) != 0) || (((flags & (1u << 17)) != 0) && att->will_be_resolved);
      const bool s_dis = ((flags & (1u << 18)) != 0) || (((flags & (1u << 19)) != 0) && att->will_be_resolved);
      const bool d_keep = ((flags & (1u << 20)) != 0) || (((flags & (1u << 17)) != 0) && !att->will_be_resolved);
      const bool s_keep = ((flags & (1u << 21)) != 0) || (((flags & (1u << 19)) != 0) && !att->will_be_resolved);
      const bool old_s = att->store, old_ss = att->store_stencil;
      if (att->format == VK_FORMAT_S8_UINT) {
         if (s_dis)
            att->store = false;
      } else if (att->format == VK_FORMAT_D32_SFLOAT_S8_UINT) {
         if (d_dis)
            att->store = false;
         if (s_dis)
            att->store_stencil = false;
      } else if (att->format == VK_FORMAT_D24_UNORM_S8_UINT) {
         if ((d_dis || s_dis) && !d_keep && !s_keep)
            att->store = false;
      } else if (!vk_format_has_stencil(att->format)) {
         if (d_dis)
            att->store = false;
      }
      if (att->store != old_s || att->store_stencil != old_ss) {
         att->cond_store_allowed = (att->store || att->store_stencil) && !att->clear_mask;
         changed = true;
      }
   }
   if (changed) {
      bool any_cond = false;
      for (uint32_t i = 0; i < pass->attachment_count; i++)
         any_cond |= pass->attachments[i].cond_load_allowed | pass->attachments[i].cond_store_allowed;
      pass->has_cond_load_store = any_cond;
      uint64_t n = ++tu_nt01_discard_hits;
      if (n == 1 || n == 200 || n == 2000)
         os_log(OS_LOG_DEFAULT, "TurnipNT01: final_store_discard hits=%llu last_flags=0x%x", (unsigned long long)n, flags);
   }
}
"""
cmd = cmd.replace(needle_mode_fn, discard_helpers, 1)

needle_force = "const bool forced_sysmem = sheng_mode == 'g' ? false : sheng_mode == 's' ? true : TU_DEBUG(SYSMEM);"
assert cmd.count(needle_force) == 1
cmd = cmd.replace(needle_force, "const bool forced_sysmem = sheng_mode == 'g' ? false : (sheng_mode == 's' || sheng_mode == 't' || sheng_mode == 'm' || sheng_mode == 'd' || sheng_mode == 'h') ? true : TU_DEBUG(SYSMEM);")

needle_strict = """   const bool strict_sysmem = sheng_mode == 's';
   for (unsigned i = 0; !(forced_sysmem && strict_sysmem) && i < cmd->state.pass->attachment_count; i++) {
      const struct tu_image_view *iview = cmd->state.attachments[i];
      if (iview && !(iview->image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) && iview->image->mem &&
          iview->image->mem->lazy && !iview->image->mem->bo)
         return false;
   }"""
assert cmd.count(needle_strict) == 1
cmd = cmd.replace(needle_strict, """   const uint64_t rp_area = (uint64_t)cmd->state.render_areas[0].extent.width * cmd->state.render_areas[0].extent.height;
   if (sheng_mode == 'd') {
      if (cmd->state.subpass && cmd->state.subpass->samples > VK_SAMPLE_COUNT_1_BIT)
         return false;
      if (cmd->state.subpass && cmd->state.subpass->color_count > 0) {
         const uint32_t a0 = cmd->state.subpass->color_attachments[0].attachment;
         if (a0 != VK_ATTACHMENT_UNUSED && cmd->state.attachments[a0]) {
            const struct tu_image_view *iv0 = cmd->state.attachments[a0];
            if (!(iv0->image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) &&
                iv0->image->mem && iv0->image->mem->lazy && !iv0->image->mem->bo)
               return false;
         }
         if (cmd->state.rp.drawcall_count > 24) {
            for (uint32_t ci = 1; ci < cmd->state.subpass->color_count; ++ci) {
               const uint32_t a = cmd->state.subpass->color_attachments[ci].attachment;
               if (a == VK_ATTACHMENT_UNUSED || !cmd->state.attachments[a])
                  continue;
               const struct tu_image_view *iv = cmd->state.attachments[a];
               if (!(iv->image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) &&
                   iv->image->mem && iv->image->mem->lazy)
                  return false;
            }
         }
      }
      cmd->state.rp.gmem_disable_reason = "TU_DEBUG(SYSMEM)";
      return true;
   }
   const bool strict_sysmem = (sheng_mode == 's') || (sheng_mode == 'm' && rp_area < 1500000ULL) || (sheng_mode == 'h' && (rp_area < 1500000ULL || cmd->state.rp.drawcall_count <= 6));
   for (unsigned i = 0; !(forced_sysmem && strict_sysmem) && i < cmd->state.pass->attachment_count; i++) {
      const struct tu_image_view *iview = cmd->state.attachments[i];
      if (iview && !(iview->image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) && iview->image->mem &&
          iview->image->mem->lazy && !iview->image->mem->bo)
         return false;
   }""")

needle_tiles_alloc = "   VkResult result = tu_allocate_transient_attachments(cmd, false);"
assert cmd.count(needle_tiles_alloc) == 1
cmd = cmd.replace(needle_tiles_alloc, """   if (cmd->state.pass == &cmd->dynamic_pass && cmd->state.framebuffer) {
      bool lazy_stripped = false;
      for (unsigned i = 0; i < cmd->state.framebuffer->attachment_count; i++) {
         const struct tu_image_view *iview = cmd->state.attachments[i];
         if (iview && !(iview->image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) &&
             iview->image->mem && iview->image->mem->lazy && !iview->image->mem->bo) {
            struct tu_render_pass_attachment *att = &cmd->dynamic_pass.attachments[i];
            if (att->load || att->load_stencil || att->store || att->store_stencil) {
               att->load = false;
               att->load_stencil = false;
               att->store = false;
               att->store_stencil = false;
               att->cond_load_allowed = false;
               att->cond_store_allowed = false;
               lazy_stripped = true;
            }
         }
      }
      if (lazy_stripped) {
         bool any_cond = false;
         for (uint32_t i = 0; i < cmd->dynamic_pass.attachment_count; i++)
            any_cond |= cmd->dynamic_pass.attachments[i].cond_load_allowed | cmd->dynamic_pass.attachments[i].cond_store_allowed;
         cmd->dynamic_pass.has_cond_load_store = any_cond;
      }
   }
""" + needle_tiles_alloc, 1)

needle_begin = """tu_CmdBeginRendering(VkCommandBuffer commandBuffer,
                     const VkRenderingInfo *pRenderingInfo)
{
   VK_FROM_HANDLE(tu_cmd_buffer, cmd, commandBuffer);"""
assert cmd.count(needle_begin) == 1
cmd = cmd.replace(needle_begin, needle_begin + "\n   tu_nt01_note_begin_rendering();", 1)

needle_end = """   if (!cmd_buffer->state.suspending) {
      tu_cs_end(&cmd_buffer->draw_cs);"""
assert cmd.count(needle_end) == 1
cmd = cmd.replace(needle_end, """   if (!cmd_buffer->state.suspending) {
      tu_nt01_apply_final_store_discard(cmd_buffer);
      tu_cs_end(&cmd_buffer->draw_cs);""", 1)

# 2d-extra. Hardware GPU pass + compute + flush profiler (tu-prof=1 -> NT01_TU_PROF in usb-kernel.log)
needle_flushes = """template <chip CHIP>
static void
tu6_emit_flushes(struct tu_cmd_buffer *cmd_buffer,
                 struct tu_cs *cs,
                 struct tu_cache_state *cache)
{
   BITMASK_ENUM(tu_cmd_flush_bits) flushes = cache->flush_bits;"""
assert cmd.count(needle_flushes) == 1
cmd = cmd.replace(needle_flushes, """static std::atomic<uint64_t> gNt01FlushStats[6];

template <chip CHIP>
static void
tu6_emit_flushes(struct tu_cmd_buffer *cmd_buffer,
                 struct tu_cs *cs,
                 struct tu_cache_state *cache)
{
   BITMASK_ENUM(tu_cmd_flush_bits) flushes = cache->flush_bits;
   if (flushes) {
      if (flushes & TU_CMD_FLAG_WAIT_FOR_IDLE) gNt01FlushStats[0].fetch_add(1, std::memory_order_relaxed);
      if (flushes & (TU_CMD_FLAG_CCU_CLEAN_COLOR | TU_CMD_FLAG_CCU_CLEAN_DEPTH)) gNt01FlushStats[1].fetch_add(1, std::memory_order_relaxed);
      if (flushes & (TU_CMD_FLAG_CCU_INVALIDATE_COLOR | TU_CMD_FLAG_CCU_INVALIDATE_DEPTH)) gNt01FlushStats[2].fetch_add(1, std::memory_order_relaxed);
      if (flushes & TU_CMD_FLAG_CACHE_CLEAN) gNt01FlushStats[3].fetch_add(1, std::memory_order_relaxed);
      if (flushes & TU_CMD_FLAG_CACHE_INVALIDATE) gNt01FlushStats[4].fetch_add(1, std::memory_order_relaxed);
      if (CHIP == A7XX && (flushes & TU_CMD_FLAG_RTU_INVALIDATE) && cmd_buffer->device->physical_device->info->props.has_rt_workaround &&
          gNt01AnyShaderUsedRt.load(std::memory_order_relaxed))
         gNt01FlushStats[5].fetch_add(1, std::memory_order_relaxed);
   }""", 1)

needle_pass_on = """static bool
tu_pass_trace_on(void)
{
   static int on = -1;
   if (on < 0)
      on = getenv("SHENG_DIAG") != NULL;
   return on;
}"""
assert cmd.count(needle_pass_on) == 1
cmd = cmd.replace(needle_pass_on, """extern "C" bool nt01_boot_arg_set(const char *arg);
extern "C" bool tu_darwin_note(uint32_t kind, const uint32_t *words, uint32_t count);

static bool
nt01_tu_prof_on(void)
{
   static int on = -1;
   if (on < 0) {
      const char *p = getprogname();
      on = (p && !strcmp(p, "backboardd") && nt01_boot_arg_set("tu-prof=1")) ? 1 : 0;
   }
   return on != 0;
}

static bool
tu_pass_trace_on(void)
{
   static int on = -1;
   if (on < 0)
      on = (getenv("SHENG_DIAG") != NULL || nt01_tu_prof_on()) ? 1 : 0;
   return on != 0;
}""", 1)

needle_cmd_render = """template <chip CHIP>
void
tu_cmd_render(struct tu_cmd_buffer *cmd_buffer,
              const VkOffset2D *fdm_offsets)
{"""
assert cmd.count(needle_cmd_render) == 1

prof_block = """#include <pthread.h>
#include <unistd.h>

struct Nt01ProfSlot {
   std::atomic<uint32_t> seq;
   uint64_t ns;
   char kind;
   uint8_t mode;
   uint16_t flags;
   uint16_t w, h, fmt, draws, instrs, tex;
   uint32_t hash;
};

static constexpr uint32_t kNt01ProfCap = 2048;
static Nt01ProfSlot gNt01ProfRing[kNt01ProfCap];
static std::atomic<uint32_t> gNt01ProfSeq{0};
static struct tu_device *gNt01ProfDev = nullptr;
static struct tu_bo *gNt01ProfBo = nullptr;
static simple_mtx_t gNt01ProfLock = SIMPLE_MTX_INITIALIZER;
static bool gNt01ProfThreadStarted = false;

static void
nt01_prof_send(const char *msg)
{
   uint32_t words[30] = {};
   words[0] = 0x4e545052u; /* 'NTPR' */
   size_t len = strlen(msg);
   if (len > 115) len = 115;
   memcpy(&words[1], msg, len);
   uint32_t cnt = 1u + (uint32_t)((len + 4u) / 4u);
   if (cnt > 30u) cnt = 30u;
   (void)tu_darwin_note(1u, words, cnt);
}

struct Nt01ProfBucket {
   bool used;
   char kind;
   uint8_t mode;
   uint16_t flags, w, h, fmt, draws, instrs, tex;
   uint32_t hash, count;
   uint64_t total_us;
};

extern "C" char gNt01CaOptInfo[116];

static void *
nt01_prof_worker(void *)
{
   bool ca_sent = false;
   uint32_t cursor = 1u;
   uint64_t prevFl[6] = {};
   for (unsigned i = 0; i < 6; ++i) prevFl[i] = gNt01FlushStats[i].load(std::memory_order_relaxed);
   for (;;) {
      usleep(5000000);
      if (!ca_sent && gNt01CaOptInfo[0]) {
         nt01_prof_send(gNt01CaOptInfo);
         ca_sent = true;
      }
      struct tu_bo *bo = p_atomic_read(&gNt01ProfBo);
      struct tu_device *dev = gNt01ProfDev;
      if (!bo || !dev) continue;
      const uint32_t head = gNt01ProfSeq.load(std::memory_order_acquire);
      if (head < cursor) continue;
      if (head - cursor >= kNt01ProfCap)
         cursor = head - (kNt01ProfCap - 64u);
      const uint64_t ripe_ns = tu_trace_clock_ns() - 120000000ULL;
      uint32_t r_cnt = 0, c_cnt = 0, lin_cnt = 0, ubwc_cnt = 0, gmem_cnt = 0;
      uint64_t r_us = 0, c_us = 0, lin_us = 0, ubwc_us = 0, gmem_us = 0;
      Nt01ProfBucket bkts[64] = {};
      for (; cursor <= head; ++cursor) {
         Nt01ProfSlot &slot = gNt01ProfRing[cursor % kNt01ProfCap];
         if (slot.seq.load(std::memory_order_acquire) != cursor)
            break;
         if (slot.ns > ripe_ns)
            break;
         const volatile uint64_t *ts = (const volatile uint64_t *)bo->map + (cursor % kNt01ProfCap) * 2u;
         const uint64_t t0 = ts[0], t1 = ts[1];
         if (!t0 || !t1 || t1 < t0)
            continue;
         const uint64_t dur_us = tu_device_ticks_to_ns(dev, t1 - t0) / 1000ULL;
         if (dur_us > 500000ULL)
            continue;
         if (slot.kind == 'R') {
            ++r_cnt; r_us += dur_us;
            if (slot.mode == 0) { ++gmem_cnt; gmem_us += dur_us; }
            if (slot.flags & 2u) { ++lin_cnt; lin_us += dur_us; }
            if (slot.flags & 4u) { ++ubwc_cnt; ubwc_us += dur_us; }
         } else {
            ++c_cnt; c_us += dur_us;
         }
         int match = -1, empty = -1, min_idx = 0;
         for (int i = 0; i < 64; ++i) {
            if (!bkts[i].used) { if (empty < 0) empty = i; continue; }
            if (bkts[i].kind == slot.kind && bkts[i].hash == slot.hash &&
                bkts[i].w == slot.w && bkts[i].h == slot.h &&
                bkts[i].mode == slot.mode && bkts[i].flags == slot.flags) {
               match = i; break;
            }
            if (bkts[i].total_us < bkts[min_idx].total_us) min_idx = i;
         }
         int idx = match >= 0 ? match : (empty >= 0 ? empty : min_idx);
         if (match < 0) {
            bkts[idx] = {true, slot.kind, slot.mode, slot.flags, slot.w, slot.h, slot.fmt,
                         slot.draws, slot.instrs, slot.tex, slot.hash, 0u, 0ULL};
         }
         bkts[idx].count += 1u;
         bkts[idx].total_us += dur_us;
      }
      uint64_t dfl[6] = {};
      for (unsigned i = 0; i < 6; ++i) {
         uint64_t cur = gNt01FlushStats[i].load(std::memory_order_relaxed);
         dfl[i] = cur - prevFl[i];
         prevFl[i] = cur;
      }
      if (r_cnt == 0 && c_cnt == 0)
         continue;
      char line[120];
      snprintf(line, sizeof(line), "S r=%u/%lluus gm=%u/%llu c=%u/%lluus ln=%u/%llu ub=%u/%llu fl=%llu/%llu/%llu/%llu",
               r_cnt, (unsigned long long)r_us, gmem_cnt, (unsigned long long)gmem_us,
               c_cnt, (unsigned long long)c_us, lin_cnt, (unsigned long long)lin_us,
               ubwc_cnt, (unsigned long long)ubwc_us,
               (unsigned long long)dfl[0], (unsigned long long)dfl[1],
               (unsigned long long)dfl[4], (unsigned long long)dfl[5]);
      nt01_prof_send(line);
      for (unsigned k = 0; k < 5u; ++k) {
         int best = -1;
         for (int i = 0; i < 64; ++i) {
            if (bkts[i].used && (best < 0 || bkts[i].total_us > bkts[best].total_us))
               best = i;
         }
         if (best < 0 || bkts[best].total_us < 1000ULL)
            break;
         const Nt01ProfBucket &b = bkts[best];
         snprintf(line, sizeof(line), "T%u %c %ux%u f=%u m=%u fl=%x dr=%u in=%u tx=%u n=%u us=%llu avg=%llu h=%08x",
                  k, b.kind, b.w, b.h, b.fmt, b.mode, b.flags, b.draws, b.instrs, b.tex,
                  b.count, (unsigned long long)b.total_us,
                  (unsigned long long)(b.total_us / (b.count ? b.count : 1u)), b.hash);
         nt01_prof_send(line);
         bkts[best].used = false;
      }
   }
   return nullptr;
}

static uint64_t
nt01_prof_alloc_slot(struct tu_device *dev, char kind, uint8_t mode, uint16_t flags,
                     uint16_t w, uint16_t h, uint16_t fmt, uint16_t draws,
                     uint16_t instrs, uint16_t tex, uint32_t hash)
{
   if (!p_atomic_read(&gNt01ProfBo)) {
      simple_mtx_lock(&gNt01ProfLock);
      if (!gNt01ProfBo && !gNt01ProfDev) {
         gNt01ProfDev = dev;
         struct tu_bo *bo = nullptr;
         if (tu_bo_init_new(dev, NULL, &bo, kNt01ProfCap * 16u, TU_BO_ALLOC_INTERNAL_RESOURCE, "nt01 prof ts") == VK_SUCCESS) {
            if (tu_bo_map(dev, bo, NULL) == VK_SUCCESS) {
               memset(bo->map, 0, kNt01ProfCap * 16u);
               p_atomic_set(&gNt01ProfBo, bo);
               if (!gNt01ProfThreadStarted) {
                  gNt01ProfThreadStarted = true;
                  pthread_t th;
                  if (pthread_create(&th, nullptr, nt01_prof_worker, nullptr) == 0)
                     pthread_detach(th);
               }
            } else {
               tu_bo_finish(dev, bo);
            }
         }
      }
      simple_mtx_unlock(&gNt01ProfLock);
   }
   struct tu_bo *bo = p_atomic_read(&gNt01ProfBo);
   if (!bo || gNt01ProfDev != dev)
      return 0;
   const uint32_t seq = gNt01ProfSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
   const uint32_t idx = seq % kNt01ProfCap;
   volatile uint64_t *ts = (volatile uint64_t *)bo->map + idx * 2u;
   ts[0] = 0;
   ts[1] = 0;
   Nt01ProfSlot &slot = gNt01ProfRing[idx];
   slot.seq.store(0u, std::memory_order_relaxed);
   slot.ns = tu_trace_clock_ns();
   slot.kind = kind;
   slot.mode = mode;
   slot.flags = flags;
   slot.w = w;
   slot.h = h;
   slot.fmt = fmt;
   slot.draws = draws;
   slot.instrs = instrs;
   slot.tex = tex;
   slot.hash = hash;
   slot.seq.store(seq, std::memory_order_release);
   return bo->iova + idx * 16ULL;
}

static uint64_t
nt01_prof_record_rp(struct tu_cmd_buffer *cmd, bool sysmem)
{
   const VkExtent2D extent = cmd->state.render_areas[0].extent;
   const struct tu_subpass *subpass = &cmd->state.pass->subpasses[0];
   uint16_t fmt = 0, flags = 0;
   for (uint32_t i = 0; i < subpass->color_count; i++) {
      const uint32_t a = subpass->color_attachments[i].attachment;
      if (a == VK_ATTACHMENT_UNUSED || !cmd->state.attachments[a])
         continue;
      const struct tu_image_view *iv = cmd->state.attachments[a];
      const struct tu_render_pass_attachment *att = &cmd->state.pass->attachments[a];
      fmt = (uint16_t)iv->vk.format;
      flags = (iv->view.is_mutable ? 1u : 0u) |
              (iv->image->layout[0].tile_mode == TILE6_LINEAR ? 2u : 0u) |
              (iv->image->layout[0].ubwc ? 4u : 0u) |
              (att->load ? 8u : 0u) |
              (att->store ? 16u : 0u) |
              (iv->image->mem && iv->image->mem->lazy ? 32u : 0u);
      break;
   }
   return nt01_prof_alloc_slot(cmd->device, 'R', sysmem ? 1u : 0u, flags,
                               (uint16_t)MIN2(extent.width, 0xffffu),
                               (uint16_t)MIN2(extent.height, 0xffffu),
                               fmt, (uint16_t)MIN2(cmd->state.rp.drawcall_count, 0xffffu),
                               cmd->state.rp.fs_instrs, cmd->state.rp.fs_tex, cmd->state.rp.fs_hash);
}

static uint64_t
nt01_prof_record_cs(struct tu_cmd_buffer *cmd, const struct tu_shader *shader,
                    uint32_t bx, uint32_t by, uint32_t bz, bool indirect, bool unaligned)
{
   const struct ir3_info *si = shader && shader->variant ? &shader->variant->info : nullptr;
   const uint16_t instrs = si ? si->instrs_count : 0;
   const uint16_t tex = si ? si->instrs_per_cat[5] : 0;
   const uint32_t hash = (shader && shader->variant) ? tu_hash32(shader->variant->blake3_str) : 0u;
   const uint16_t ls = (shader && shader->variant) ? (uint16_t)(shader->variant->local_size[0] * shader->variant->local_size[1]) : 0u;
   const uint16_t flags = (indirect ? 1u : 0u) | (unaligned ? 2u : 0u);
   return nt01_prof_alloc_slot(cmd->device, 'C', unaligned ? 1u : 0u, flags,
                               (uint16_t)MIN2(bx, 0xffffu),
                               (uint16_t)MIN2(by * MAX2(bz, 1u), 0xffffu),
                               ls, 1u, instrs, tex, hash);
}

""" + needle_cmd_render
cmd = cmd.replace(needle_cmd_render, prof_block, 1)

needle_render_body = """   if (sysmem)
      tu_cmd_render_sysmem<CHIP>(cmd_buffer, rp_ctx);
   else
      tu_cmd_render_tiles<CHIP>(cmd_buffer, rp_ctx, fdm_offsets);"""
assert cmd.count(needle_render_body) == 1
cmd = cmd.replace(needle_render_body, """   const uint64_t nt01_rp_ts = nt01_tu_prof_on() ? nt01_prof_record_rp(cmd_buffer, sysmem) : 0;
   if (nt01_rp_ts)
      tu_pass_stamp<CHIP>(&cmd_buffer->cs, nt01_rp_ts);
   if (sysmem)
      tu_cmd_render_sysmem<CHIP>(cmd_buffer, rp_ctx);
   else
      tu_cmd_render_tiles<CHIP>(cmd_buffer, rp_ctx, fdm_offsets);
   if (nt01_rp_ts)
      tu_pass_stamp<CHIP>(&cmd_buffer->cs, nt01_rp_ts + 8);""", 1)

needle_cs_start = "   tu_emit_cache_flush<CHIP>(cmd);\n\n   /* note: no reason to have this in a separate IB */\n   tu_cs_emit_state_ib(cs, tu_emit_consts<CHIP>(cmd, true));"
assert cmd.count(needle_cs_start) == 1
cmd = cmd.replace(needle_cs_start, "   const uint64_t nt01_cs_ts = nt01_tu_prof_on() ? nt01_prof_record_cs(cmd, shader, info->blocks[0], info->blocks[1], info->blocks[2], info->indirect != 0, info->unaligned) : 0;\n   if (nt01_cs_ts)\n      tu_pass_stamp<CHIP>(cs, nt01_cs_ts);\n\n" + needle_cs_start, 1)

needle_cs_end = "   cmd->state.total_dispatches++;\n}"
assert cmd.count(needle_cs_end) == 1
cmd = cmd.replace(needle_cs_end, "   if (nt01_cs_ts)\n      tu_pass_stamp<CHIP>(cs, nt01_cs_ts + 8);\n   cmd->state.total_dispatches++;\n}", 1)

patched["tu_cmd_buffer.cc"] = cmd
(OUT / "tu_cmd_buffer.cc").write_text(cmd)

# 2e. Write Objective-C++ runtime hook tu_nt01_objc.mm for NBCommandBuffer / NBRenderEncoder / NBEncoder
objc_mm = """#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" bool nt01_boot_arg_set(const char *arg);
extern "C" bool tu_darwin_note(uint32_t kind, const uint32_t *words, uint32_t count);
extern "C" __attribute__((visibility("default"))) bool tu_nt01_maybe_boost_lowering_thread(void);

static char kNt01EncStateKey;
static SEL gSelSetBlendColor = nullptr;

static id (*gOrigRenderEncWithDesc)(id, SEL, MTLRenderPassDescriptor *) = nullptr;
static void (*gOrigSetBlendColor)(id, SEL, float, float, float, float) = nullptr;
static void (*gOrigEndEncoding)(id, SEL) = nullptr;
static void (*gOrigSetColorStore)(id, SEL, MTLStoreAction, NSUInteger) = nullptr;
static void (*gOrigSetDepthStore)(id, SEL, MTLStoreAction) = nullptr;
static void (*gOrigSetStencilStore)(id, SEL, MTLStoreAction) = nullptr;

@interface Nt01RenderEncState : NSObject {
@public
   uint8_t colorStores[8];
   uint8_t depthStore;
   uint8_t stencilStore;
}
@end

@implementation Nt01RenderEncState
- (instancetype)init {
   if ((self = [super init])) {
      memset(colorStores, 0xff, sizeof(colorStores));
      depthStore = 0xff;
      stencilStore = 0xff;
   }
   return self;
}
@end

static inline Nt01RenderEncState *
nt01_get_state(id obj, bool create)
{
   Nt01RenderEncState *st = (Nt01RenderEncState *)objc_getAssociatedObject(obj, &kNt01EncStateKey);
   if (!st && create) {
      st = [[Nt01RenderEncState alloc] init];
      objc_setAssociatedObject(obj, &kNt01EncStateKey, st, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
   }
   return st;
}

static std::atomic<uint32_t> gNt01MsaaPending{0};
static ptrdiff_t gOffTraceNumber = -1;
static bool gIsBackboardd = false;
static thread_local uint64_t tlsLastSharedCbTnum = 0;

static inline bool
nt01_tex_is_shared(id<MTLTexture> tex)
{
   return tex && (tex.storageMode == MTLStorageModeShared || tex.iosurface != nullptr);
}

static id
nt01_swizzled_renderCommandEncoderWithDescriptor(id self, SEL _cmd, MTLRenderPassDescriptor *desc)
{
   if (!desc)
      return gOrigRenderEncWithDesc(self, _cmd, desc);
   id attArr = desc.colorAttachments;
   static SEL descAtIdxSel = sel_registerName("_descriptorAtIndex:");
   static bool checkedSel = false, hasDescSel = false;
   if (!checkedSel) {
      hasDescSel = [attArr respondsToSelector:descAtIdxSel];
      checkedSel = true;
   }
   auto fastDesc = [&](NSUInteger idx) -> id {
      return hasDescSel ? ((id (*)(id, SEL, NSUInteger))objc_msgSend)(attArr, descAtIdxSel, idx) : nil;
   };
   MTLRenderPassColorAttachmentDescriptor *ca0 = hasDescSel
      ? (MTLRenderPassColorAttachmentDescriptor *)fastDesc(0)
      : desc.colorAttachments[0];
   id<MTLTexture> tex0 = ca0 ? ca0.texture : nil;
   if (gIsBackboardd && gOffTraceNumber >= 0) {
      id<MTLTexture> rtex0 = ca0 ? ca0.resolveTexture : nil;
      bool sharedOut = nt01_tex_is_shared(tex0) || nt01_tex_is_shared(rtex0);
      if (!sharedOut && hasDescSel) {
         if (MTLRenderPassColorAttachmentDescriptor *ca1 = (MTLRenderPassColorAttachmentDescriptor *)fastDesc(1))
            sharedOut = nt01_tex_is_shared(ca1.texture) || nt01_tex_is_shared(ca1.resolveTexture);
      }
      if (sharedOut) {
         const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
         tlsLastSharedCbTnum = *(const uint64_t *)(raw + gOffTraceNumber);
      }
   }
   const bool isMsaa = (tex0 && tex0.sampleCount > 1) ||
                       (ca0 && ca0.storeAction == MTLStoreActionMultisampleResolve);
   if (!isMsaa)
      return gOrigRenderEncWithDesc(self, _cmd, desc);
   gNt01MsaaPending.fetch_add(1u, std::memory_order_relaxed);
   id enc = gOrigRenderEncWithDesc(self, _cmd, desc);
   if (!enc) {
      gNt01MsaaPending.fetch_sub(1u, std::memory_order_relaxed);
      return enc;
   }
   Nt01RenderEncState *st = nt01_get_state(enc, true);
   st->colorStores[0] = tex0 ? (uint8_t)ca0.storeAction : 0xff;
   for (unsigned i = 1; i < 8; i++)
      st->colorStores[i] = 0xff;
   MTLRenderPassDepthAttachmentDescriptor *da = hasDescSel
      ? (MTLRenderPassDepthAttachmentDescriptor *)fastDesc(8)
      : desc.depthAttachment;
   st->depthStore = (da && da.texture) ? (uint8_t)da.storeAction : 0xff;
   MTLRenderPassStencilAttachmentDescriptor *sa = hasDescSel
      ? (MTLRenderPassStencilAttachmentDescriptor *)fastDesc(9)
      : desc.stencilAttachment;
   st->stencilStore = (sa && sa.texture) ? (uint8_t)sa.storeAction : 0xff;
   return enc;
}

static void
nt01_swizzled_setColorStoreAction(id self, SEL _cmd, MTLStoreAction action, NSUInteger idx)
{
   if (idx < 8 && gNt01MsaaPending.load(std::memory_order_relaxed)) {
      if (Nt01RenderEncState *st = nt01_get_state(self, false)) {
         if (st->colorStores[idx] != 0xff)
            st->colorStores[idx] = (uint8_t)action;
      }
   }
   if (gOrigSetColorStore)
      gOrigSetColorStore(self, _cmd, action, idx);
}

static void
nt01_swizzled_setDepthStoreAction(id self, SEL _cmd, MTLStoreAction action)
{
   if (gNt01MsaaPending.load(std::memory_order_relaxed)) {
      if (Nt01RenderEncState *st = nt01_get_state(self, false)) {
         if (st->depthStore != 0xff)
            st->depthStore = (uint8_t)action;
      }
   }
   if (gOrigSetDepthStore)
      gOrigSetDepthStore(self, _cmd, action);
}

static void
nt01_swizzled_setStencilStoreAction(id self, SEL _cmd, MTLStoreAction action)
{
   if (gNt01MsaaPending.load(std::memory_order_relaxed)) {
      if (Nt01RenderEncState *st = nt01_get_state(self, false)) {
         if (st->stencilStore != 0xff)
            st->stencilStore = (uint8_t)action;
      }
   }
   if (gOrigSetStencilStore)
      gOrigSetStencilStore(self, _cmd, action);
}

static void
nt01_noop_setColorStoreOptions(id, SEL, MTLStoreActionOptions, NSUInteger) {}
static void
nt01_noop_setDsStoreOptions(id, SEL, MTLStoreActionOptions) {}

static void
nt01_swizzled_endEncoding(id self, SEL _cmd)
{
   if (gNt01MsaaPending.load(std::memory_order_relaxed)) {
      if (Nt01RenderEncState *st = nt01_get_state(self, false)) {
         uint32_t flags = 0;
         for (unsigned i = 0; i < 8; i++) {
            const uint8_t s = st->colorStores[i];
            if (s == (uint8_t)MTLStoreActionDontCare)
               flags |= (1u << i);
            else if (s == (uint8_t)MTLStoreActionMultisampleResolve)
               flags |= (1u << (8 + i));
         }
         if (st->depthStore != 0xff) {
            if (st->depthStore == (uint8_t)MTLStoreActionDontCare)
               flags |= (1u << 16);
            else if (st->depthStore == (uint8_t)MTLStoreActionMultisampleResolve)
               flags |= (1u << 17);
            else
               flags |= (1u << 20);
         }
         if (st->stencilStore != 0xff) {
            if (st->stencilStore == (uint8_t)MTLStoreActionDontCare)
               flags |= (1u << 18);
            else if (st->stencilStore == (uint8_t)MTLStoreActionMultisampleResolve)
               flags |= (1u << 19);
            else
               flags |= (1u << 21);
         }
         if ((flags & 0x000fffffu) != 0 && gOrigSetBlendColor) {
            const uint32_t tag0 = 0x3ed5a5a5u;
            const uint32_t raw1 = 0x3f800000u | (flags & 0xffffu);
            const uint32_t raw2 = 0x3f800000u | ((flags >> 16) & 0xffffu);
            float f0 = 0.0f, f1 = 0.0f, f2 = 0.0f;
            memcpy(&f0, &tag0, 4);
            memcpy(&f1, &raw1, 4);
            memcpy(&f2, &raw2, 4);
            gOrigSetBlendColor(self, gSelSetBlendColor, f0, f1, f2, 0.0f);
         }
         objc_setAssociatedObject(self, &kNt01EncStateKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
         gNt01MsaaPending.fetch_sub(1u, std::memory_order_relaxed);
      }
   }
   gOrigEndEncoding(self, _cmd);
}

static id (*gOrigCbInit)(id, SEL) = nullptr;
static void (*gOrigOwn)(id, SEL, id) = nullptr;
static void (*gOrigCommit)(id, SEL) = nullptr;
static void (*gOrigSubmit)(id, SEL) = nullptr;
static void (*gOrigDidSchedule)(id, SEL) = nullptr;
static void (*gOrigFireEarly)(id, SEL) = nullptr;
static void (*gOrigFinish)(id, SEL) = nullptr;
static MTLCommandBufferStatus (*gOrigStatus)(id, SEL) = nullptr;
static BOOL (*gOrigFailedLocally)(id, SEL) = nullptr;
static void (*gOrigWaitCompleted)(id, SEL) = nullptr;
static void (*gOrigWaitScheduled)(id, SEL) = nullptr;

static ptrdiff_t gOffCreatedUs = -1;
static ptrdiff_t gOffEarlyEligible = -1;
static ptrdiff_t gOffEncodedWork = -1;
static SEL gSelSetSurfaces = nullptr;
static SEL gSelCompletedHandlers = nullptr;
static SEL gSelScheduledHandlers = nullptr;
static SEL gSelCommittedUs = nullptr;
static SEL gSelNativePres = nullptr;
static SEL gSelQueue = nullptr;
static SEL gSelCompletionQueue = nullptr;
static SEL gSelFailedLocally = nullptr;
static bool gEarlyCbEnabled = false;
static bool gFastSchedEnabled = false;
static bool gFastSchedActive = false;
static dispatch_semaphore_t gEarlyPresSem = nullptr;
static dispatch_semaphore_t gEarlyAuxSem = nullptr;
static os_unfair_lock gEarlyHeldLock = OS_UNFAIR_LOCK_INIT;
static struct { uint64_t traceNum; uint8_t kind; } gEarlyHeldSlots[32] = {};
static uint64_t gFastSchedSlots[64] = {};

struct Nt01NtcbSlot {
   uint64_t tnum;
   uint64_t startUs;
   uint32_t seq;
};
static os_unfair_lock gNtcbLock = OS_UNFAIR_LOCK_INIT;
static Nt01NtcbSlot gNtcbSlots[32] = {};
static uint32_t gNtcbCommittedSeq = 0;
static uint32_t gNtcbNoteGen = 0;
static uint32_t gNtcbLastDone = 0;

static std::atomic<uint64_t> gCbCommits{0}, gCbFinishes{0}, gCbElig{0};
static std::atomic<uint64_t> gCbFireCalls{0}, gCbEarlyFired{0}, gCbFastSched{0};
static std::atomic<uint64_t> gCbEncUs{0}, gCbSubUs{0}, gCbGpuUs{0};
static std::atomic<uint64_t> gCbDidSchedCalls{0}, gCbDidSchedUs{0}, gCbDarSubCalls{0};
static std::atomic<uint64_t> gCbRunCalls{0}, gCbRunUs{0};
static std::atomic<uint64_t> gCbLastFinishUs{0}, gCbGapCnt{0}, gCbGapUs{0};
static std::atomic<uint64_t> gCbWaitComp{0}, gCbWaitCompUs{0}, gCbWaitSched{0}, gCbWaitSchedUs{0};

static os_unfair_lock gSchedRefLock = OS_UNFAIR_LOCK_INIT;
static std::atomic<int> gRefPri{0};
static std::atomic<uint32_t> gT1Tid{0}, gT2Tid{0};
static int gRefPol = SCHED_OTHER;
static char gT1Name[24] = "?";
static int gT1Pol = 0, gT1Pri = 0;
static std::atomic<bool> gT2Recorded{false};
static char gT2Name[24] = "?";
static int gT2OldPol = 0, gT2OldPri = 0, gT2NewPol = 0, gT2NewPri = 0, gT2Rc = -1;
static std::atomic<bool> gT3Recorded{false};
static char gT3Name[24] = "none";
static int gT3OldPol = 0, gT3OldPri = 0, gT3NewPol = 0, gT3NewPri = 0, gT3Rc = -1;
static bool gNoAdoptSched = false;

static inline uint64_t
nt01_now_us(void)
{
   return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000ULL;
}

extern "C" __attribute__((visibility("default"))) bool
tu_nt01_maybe_boost_lowering_thread(void)
{
   if (!gIsBackboardd)
      return true;
   const int targetPri = gRefPri.load(std::memory_order_acquire);
   const uint32_t t2 = gT2Tid.load(std::memory_order_acquire);
   if (targetPri <= 0 || t2 == 0)
      return false;
   const uint32_t me = (uint32_t)pthread_mach_thread_np(pthread_self());
   if (me == gT1Tid.load(std::memory_order_relaxed) || me == t2)
      return true;
   os_unfair_lock_lock(&gSchedRefLock);
   char nm[24] = {};
   pthread_getname_np(pthread_self(), nm, sizeof(nm));
   strlcpy(gT3Name, nm[0] ? nm : "anon", sizeof(gT3Name));
   sched_param curSp = {};
   pthread_getschedparam(pthread_self(), &gT3OldPol, &curSp);
   gT3OldPri = curSp.sched_priority;
   gT3NewPol = gT3OldPol;
   gT3NewPri = gT3OldPri;
   if (!gNoAdoptSched && (gRefPol != SCHED_OTHER || targetPri > gT3OldPri)) {
      sched_param targetSp = {};
      targetSp.sched_priority = targetPri;
      gT3Rc = pthread_setschedparam(pthread_self(), gRefPol, &targetSp);
      sched_param afterSp = {};
      pthread_getschedparam(pthread_self(), &gT3NewPol, &afterSp);
      gT3NewPri = afterSp.sched_priority;
   }
   gT3Recorded.store(true, std::memory_order_release);
   os_unfair_lock_unlock(&gSchedRefLock);
   return true;
}

static id
nt01_swizzled_cb_init(id self, SEL _cmd)
{
   id obj = gOrigCbInit(self, _cmd);
   if (obj && gSelSetSurfaces)
      ((void (*)(id, SEL, id))objc_msgSend)(obj, gSelSetSurfaces, nil);
   return obj;
}

static void
nt01_cb_send_note(const char *msg)
{
   uint32_t words[30] = {};
   words[0] = 0x4e545052u; /* 'NTPR' */
   size_t len = strlen(msg);
   if (len > 115) len = 115;
   memcpy(&words[1], msg, len);
   uint32_t cnt = 1u + (uint32_t)((len + 4u) / 4u);
   if (cnt > 30u) cnt = 30u;
   (void)tu_darwin_note(1u, words, cnt);
}

static bool
nt01_early_hold_put(uint64_t tnum, uint8_t kind)
{
   if (!tnum || !kind)
      return false;
   os_unfair_lock_lock(&gEarlyHeldLock);
   bool ok = false;
   for (unsigned i = 0; i < 32; ++i) {
      if (gEarlyHeldSlots[i].traceNum == 0) {
         gEarlyHeldSlots[i].traceNum = tnum;
         gEarlyHeldSlots[i].kind = kind;
         ok = true;
         break;
      }
   }
   os_unfair_lock_unlock(&gEarlyHeldLock);
   return ok;
}

static bool
nt01_early_hold_has(uint64_t tnum)
{
   if (!tnum)
      return false;
   bool found = false;
   os_unfair_lock_lock(&gEarlyHeldLock);
   for (unsigned i = 0; i < 32; ++i) {
      if (gEarlyHeldSlots[i].traceNum == tnum) {
         found = true;
         break;
      }
   }
   os_unfair_lock_unlock(&gEarlyHeldLock);
   return found;
}

static uint8_t
nt01_early_hold_take(uint64_t tnum)
{
   if (!tnum)
      return 0;
   uint8_t kind = 0;
   os_unfair_lock_lock(&gEarlyHeldLock);
   for (unsigned i = 0; i < 32; ++i) {
      if (gEarlyHeldSlots[i].traceNum == tnum) {
         kind = gEarlyHeldSlots[i].kind;
         gEarlyHeldSlots[i].traceNum = 0;
         gEarlyHeldSlots[i].kind = 0;
         break;
      }
   }
   os_unfair_lock_unlock(&gEarlyHeldLock);
   return kind;
}

struct Nt01OwnTlsSlot {
   uint64_t traceNum;
   uintptr_t key;
};
static thread_local Nt01OwnTlsSlot tlsOwnHash[256] = {};

static void
nt01_swizzled_own(id self, SEL _cmd, id resource)
{
   if (resource && gOffTraceNumber >= 0) {
      const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
      const uint64_t tnum = *(const uint64_t *)(raw + gOffTraceNumber);
      if (tnum != 0) {
         const uintptr_t rKey = (uintptr_t)(__bridge void *)resource;
         const uint32_t idx = (uint32_t)(((rKey >> 4) ^ (rKey >> 12) ^ (rKey >> 20)) & 255u);
         Nt01OwnTlsSlot &s0 = tlsOwnHash[idx];
         if (s0.traceNum == tnum && s0.key == rKey)
            return;
         Nt01OwnTlsSlot &s1 = tlsOwnHash[(idx + 1u) & 255u];
         if (s1.traceNum == tnum && s1.key == rKey)
            return;
         if (s0.traceNum != tnum) {
            s0.traceNum = tnum;
            s0.key = rKey;
         } else {
            s1.traceNum = tnum;
            s1.key = rKey;
         }
      }
   }
   gOrigOwn(self, _cmd, resource);
}

static void
nt01_fast_sched_put(uint64_t tnum)
{
   if (!tnum) return;
   os_unfair_lock_lock(&gEarlyHeldLock);
   unsigned emptyIdx = 64;
   for (unsigned i = 0; i < 64; ++i) {
      if (gFastSchedSlots[i] == tnum) { emptyIdx = 64; goto out; }
      if (emptyIdx == 64 && gFastSchedSlots[i] == 0) emptyIdx = i;
   }
   if (emptyIdx < 64)
      gFastSchedSlots[emptyIdx] = tnum;
   else
      gFastSchedSlots[(unsigned)(tnum & 63u)] = tnum;
out:
   os_unfair_lock_unlock(&gEarlyHeldLock);
}

static bool
nt01_fast_sched_has(uint64_t tnum)
{
   if (!tnum) return false;
   bool found = false;
   os_unfair_lock_lock(&gEarlyHeldLock);
   for (unsigned i = 0; i < 64; ++i) {
      if (gFastSchedSlots[i] == tnum) { found = true; break; }
   }
   os_unfair_lock_unlock(&gEarlyHeldLock);
   return found;
}

static void
nt01_fast_sched_clear(uint64_t tnum)
{
   if (!tnum) return;
   os_unfair_lock_lock(&gEarlyHeldLock);
   for (unsigned i = 0; i < 64; ++i) {
      if (gFastSchedSlots[i] == tnum) { gFastSchedSlots[i] = 0; break; }
   }
   os_unfair_lock_unlock(&gEarlyHeldLock);
}

static uint32_t
nt01_ntcb_done_locked(void)
{
   bool hasAny = false;
   uint32_t minSeq = 0;
   for (unsigned i = 0; i < 32; ++i) {
      if (gNtcbSlots[i].tnum != 0) {
         if (!hasAny || int32_t(gNtcbSlots[i].seq - minSeq) < 0) {
            minSeq = gNtcbSlots[i].seq;
            hasAny = true;
         }
      }
   }
   return hasAny ? (minSeq - 1u) : gNtcbCommittedSeq;
}

static inline void
nt01_ntcb_send_note(uint32_t gen, uint32_t comm, uint32_t done)
{
   uint32_t words[4] = { 0x4e544342u, gen, comm, done };
   (void)tu_darwin_note(1u, words, 4u);
}

static void
nt01_ntcb_begin(uint64_t tnum, uint64_t nowUs)
{
   if (!tnum) return;
   uint32_t gen = 0, comm = 0, done = 0;
   os_unfair_lock_lock(&gNtcbLock);
   unsigned freeIdx = 32, oldestIdx = 0;
   uint64_t oldestUs = UINT64_MAX;
   for (unsigned i = 0; i < 32; ++i) {
      if (gNtcbSlots[i].tnum != 0 && nowUs > gNtcbSlots[i].startUs && (nowUs - gNtcbSlots[i].startUs) > 100000ULL) {
         gNtcbSlots[i] = {};
      }
      if (gNtcbSlots[i].tnum == 0) {
         if (freeIdx == 32) freeIdx = i;
      } else if (gNtcbSlots[i].startUs < oldestUs) {
         oldestUs = gNtcbSlots[i].startUs;
         oldestIdx = i;
      }
   }
   const unsigned slot = freeIdx < 32 ? freeIdx : oldestIdx;
   comm = ++gNtcbCommittedSeq;
   if (comm == 0) comm = ++gNtcbCommittedSeq;
   gNtcbSlots[slot] = { tnum, nowUs, comm };
   done = nt01_ntcb_done_locked();
   gNtcbLastDone = done;
   gen = ++gNtcbNoteGen;
   os_unfair_lock_unlock(&gNtcbLock);
   nt01_ntcb_send_note(gen, comm, done);
}

static void
nt01_ntcb_complete(uint64_t tnum)
{
   if (!tnum) return;
   bool send = false;
   uint32_t gen = 0, comm = 0, done = 0;
   os_unfair_lock_lock(&gNtcbLock);
   bool removed = false;
   for (unsigned i = 0; i < 32; ++i) {
      if (gNtcbSlots[i].tnum == tnum) {
         gNtcbSlots[i] = {};
         removed = true;
      }
   }
   if (removed) {
      comm = gNtcbCommittedSeq;
      done = nt01_ntcb_done_locked();
      if (done != gNtcbLastDone) {
         gNtcbLastDone = done;
         gen = ++gNtcbNoteGen;
         send = true;
      }
   }
   os_unfair_lock_unlock(&gNtcbLock);
   if (send)
      nt01_ntcb_send_note(gen, comm, done);
}

extern "C" __attribute__((visibility("default"))) void
nt01_ntcb_on_darwin_submit(void)
{
   gCbDarSubCalls.fetch_add(1, std::memory_order_relaxed);
}

static void
nt01_swizzled_commit(id self, SEL _cmd)
{
   const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
   const uint64_t created = gOffCreatedUs >= 0 ? *(const uint64_t *)(raw + gOffCreatedUs) : 0;
   const BOOL elig = gOffEarlyEligible >= 0 ? *(const BOOL *)(raw + gOffEarlyEligible) : NO;
   const uint64_t tnum = gOffTraceNumber >= 0 ? *(const uint64_t *)(raw + gOffTraceNumber) : 0;
   const uint64_t prevFin = gCbLastFinishUs.load(std::memory_order_relaxed);
   if (created && prevFin && created >= prevFin && (created - prevFin) < 200000ULL) {
      gCbGapCnt.fetch_add(1, std::memory_order_relaxed);
      gCbGapUs.fetch_add(created - prevFin, std::memory_order_relaxed);
   }
   int pol = SCHED_OTHER;
   sched_param sp = {};
   if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && sp.sched_priority > gRefPri.load(std::memory_order_relaxed)) {
      os_unfair_lock_lock(&gSchedRefLock);
      if (sp.sched_priority > gRefPri.load(std::memory_order_relaxed)) {
         char nm[24] = {};
         pthread_getname_np(pthread_self(), nm, sizeof(nm));
         strlcpy(gT1Name, nm[0] ? nm : "anon", sizeof(gT1Name));
         gT1Pol = pol;
         gT1Pri = sp.sched_priority;
         gT1Tid.store((uint32_t)pthread_mach_thread_np(pthread_self()), std::memory_order_relaxed);
         gRefPol = pol;
         gRefPri.store(sp.sched_priority, std::memory_order_release);
      }
      os_unfair_lock_unlock(&gSchedRefLock);
   }
   const bool useFastSched = gFastSchedActive && elig && tnum != 0;
   NSArray *schedHandlers = nil;
   if (useFastSched) {
      if (gSelScheduledHandlers) {
         NSMutableArray *sh = ((NSMutableArray *(*)(id, SEL))objc_msgSend)(self, gSelScheduledHandlers);
         if (sh && sh.count > 0) {
            schedHandlers = [sh copy];
            [sh removeAllObjects];
         }
      }
      nt01_fast_sched_put(tnum);
      nt01_ntcb_begin(tnum, nt01_now_us());
   }
   gOrigCommit(self, _cmd);
   if (useFastSched) {
      const BOOL failed = gOrigFailedLocally && gOrigFailedLocally(self, gSelFailedLocally);
      if (failed) {
         nt01_fast_sched_clear(tnum);
         nt01_ntcb_complete(tnum);
      }
      for (MTLCommandBufferHandler block in schedHandlers)
         block((id<MTLCommandBuffer>)self);
   }
   const uint64_t commUs = gSelCommittedUs ? ((uint64_t (*)(id, SEL))objc_msgSend)(self, gSelCommittedUs) : nt01_now_us();
   gCbCommits.fetch_add(1, std::memory_order_relaxed);
   if (elig) gCbElig.fetch_add(1, std::memory_order_relaxed);
   if (created && commUs >= created && (commUs - created) < 1000000ULL)
      gCbEncUs.fetch_add(commUs - created, std::memory_order_relaxed);
}

static MTLCommandBufferStatus
nt01_swizzled_status(id self, SEL _cmd)
{
   const MTLCommandBufferStatus orig = gOrigStatus(self, _cmd);
   if (orig == MTLCommandBufferStatusError || gOffTraceNumber < 0)
      return orig;
   if (gOrigFailedLocally && gOrigFailedLocally(self, gSelFailedLocally))
      return orig;
   const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
   const uint64_t tnum = *(const uint64_t *)(raw + gOffTraceNumber);
   if (!tnum)
      return orig;
   if (gEarlyCbEnabled && nt01_early_hold_has(tnum))
      return MTLCommandBufferStatusCompleted;
   if (gFastSchedActive && orig < MTLCommandBufferStatusScheduled && nt01_fast_sched_has(tnum))
      return MTLCommandBufferStatusScheduled;
   return orig;
}

static void
nt01_swizzled_submit(id self, SEL _cmd)
{
   const uint64_t t0 = nt01_now_us();
   gOrigSubmit(self, _cmd);
   const uint64_t t1 = nt01_now_us();
   gCbRunCalls.fetch_add(1, std::memory_order_relaxed);
   if (t1 > t0)
      gCbRunUs.fetch_add(t1 - t0, std::memory_order_relaxed);
}

static void
nt01_swizzled_didSchedule(id self, SEL _cmd)
{
   gOrigDidSchedule(self, _cmd);
   const uint64_t now = nt01_now_us();
   const uint64_t commUs = gSelCommittedUs ? ((uint64_t (*)(id, SEL))objc_msgSend)(self, gSelCommittedUs) : 0;
   gCbDidSchedCalls.fetch_add(1, std::memory_order_relaxed);
   if (commUs && now >= commUs && (now - commUs) < 1000000ULL)
      gCbDidSchedUs.fetch_add(now - commUs, std::memory_order_relaxed);
   if (gFastSchedActive && gOffTraceNumber >= 0) {
      const uint8_t *raw0 = (const uint8_t *)(__bridge const void *)self;
      const uint64_t tn0 = *(const uint64_t *)(raw0 + gOffTraceNumber);
      if (tn0)
         nt01_ntcb_complete(tn0);
   }
}

static void
nt01_swizzled_fireEarly(id self, SEL _cmd)
{
   gOrigFireEarly(self, _cmd);
   gCbFireCalls.fetch_add(1, std::memory_order_relaxed);
   const uint64_t now = nt01_now_us();
   const uint64_t commUs = gSelCommittedUs ? ((uint64_t (*)(id, SEL))objc_msgSend)(self, gSelCommittedUs) : 0;
   if (commUs && now >= commUs && (now - commUs) < 1000000ULL)
      gCbSubUs.fetch_add(now - commUs, std::memory_order_relaxed);

   if (!gT2Recorded.load(std::memory_order_relaxed) && gRefPri.load(std::memory_order_acquire) > 0) {
      os_unfair_lock_lock(&gSchedRefLock);
      if (!gT2Recorded.load(std::memory_order_relaxed)) {
         char nm[24] = {};
         pthread_getname_np(pthread_self(), nm, sizeof(nm));
         strlcpy(gT2Name, nm[0] ? nm : "anon", sizeof(gT2Name));
         sched_param curSp = {};
         pthread_getschedparam(pthread_self(), &gT2OldPol, &curSp);
         gT2OldPri = curSp.sched_priority;
         gT2NewPol = gT2OldPol;
         gT2NewPri = gT2OldPri;
         if (!gNoAdoptSched && (gRefPol != SCHED_OTHER || gRefPri.load(std::memory_order_relaxed) > gT2OldPri)) {
            sched_param targetSp = {};
            targetSp.sched_priority = gRefPri.load(std::memory_order_relaxed);
            gT2Rc = pthread_setschedparam(pthread_self(), gRefPol, &targetSp);
            sched_param afterSp = {};
            pthread_getschedparam(pthread_self(), &gT2NewPol, &afterSp);
            gT2NewPri = afterSp.sched_priority;
         }
         gT2Recorded.store(true, std::memory_order_release);
         gT2Tid.store((uint32_t)pthread_mach_thread_np(pthread_self()), std::memory_order_release);
      }
      os_unfair_lock_unlock(&gSchedRefLock);
   }

   if (!gEarlyCbEnabled || !gEarlyPresSem || !gEarlyAuxSem || gOffTraceNumber < 0 || gOffEncodedWork < 0)
      return;
   if (gOrigFailedLocally && gOrigFailedLocally(self, gSelFailedLocally))
      return;
   const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
   const uint64_t tnum = *(const uint64_t *)(raw + gOffTraceNumber);
   struct EncodedWorkLayout { uint32_t passes, draws, dispatches, blits; uint64_t pixels; };
   const EncodedWorkLayout *ew = (const EncodedWorkLayout *)(raw + gOffEncodedWork);
   if (!tnum || (ew->passes == 0 && ew->dispatches == 0 && ew->blits == 0))
      return;
   NSMutableArray *ch = ((NSMutableArray *(*)(id, SEL))objc_msgSend)(self, gSelCompletedHandlers);
   if (!ch)
      return;
   bool hasAny = false;
   @synchronized(self) {
      hasAny = ch.count > 0;
   }
   if (!hasAny)
      return;
   if (dispatch_semaphore_wait(gEarlyPresSem, dispatch_time(DISPATCH_TIME_NOW, 250LL * NSEC_PER_MSEC)) != 0)
      return;
   NSArray *handlers = nil;
   @synchronized(self) {
      if (ch.count > 0 && nt01_early_hold_put(tnum, 1u)) {
         handlers = [ch copy];
         [ch removeAllObjects];
      }
   }
   if (!handlers.count) {
      dispatch_semaphore_signal(gEarlyPresSem);
      return;
   }
   gCbEarlyFired.fetch_add(1, std::memory_order_relaxed);
   id qObj = ((id (*)(id, SEL))objc_msgSend)(self, gSelQueue);
   dispatch_queue_t dq = nil;
   if (qObj && [qObj respondsToSelector:gSelCompletionQueue])
      dq = ((dispatch_queue_t (*)(id, SEL))objc_msgSend)(qObj, gSelCompletionQueue);
   if (!dq)
      dq = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
   dispatch_async(dq, ^{
      for (MTLCommandBufferHandler block in handlers)
         block((id<MTLCommandBuffer>)self);
   });
}

static void
nt01_swizzled_finish(id self, SEL _cmd)
{
   uint64_t tnum = 0;
   if (gOffTraceNumber >= 0) {
      const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
      tnum = *(const uint64_t *)(raw + gOffTraceNumber);
   }
   const uint64_t now = nt01_now_us();
   const uint64_t commUs = gSelCommittedUs ? ((uint64_t (*)(id, SEL))objc_msgSend)(self, gSelCommittedUs) : 0;
   if (commUs && now >= commUs && (now - commUs) < 1000000ULL) {
      gCbFinishes.fetch_add(1, std::memory_order_relaxed);
      gCbGpuUs.fetch_add(now - commUs, std::memory_order_relaxed);
   }
   gCbLastFinishUs.store(now, std::memory_order_relaxed);
   gOrigFinish(self, _cmd);
   if (tnum) {
      if (gFastSchedActive) {
         nt01_ntcb_complete(tnum);
         nt01_fast_sched_clear(tnum);
      }
      if (gEarlyCbEnabled) {
         const uint8_t kind = nt01_early_hold_take(tnum);
         if (kind == 1u && gEarlyPresSem)
            dispatch_semaphore_signal(gEarlyPresSem);
      }
   }
}

static void
nt01_swizzled_waitCompleted(id self, SEL _cmd)
{
   const uint64_t t0 = nt01_now_us();
   gOrigWaitCompleted(self, _cmd);
   const uint64_t t1 = nt01_now_us();
   gCbWaitComp.fetch_add(1, std::memory_order_relaxed);
   if (t1 > t0) gCbWaitCompUs.fetch_add(t1 - t0, std::memory_order_relaxed);
}

static void
nt01_swizzled_waitScheduled(id self, SEL _cmd)
{
   if (gFastSchedActive && gOffTraceNumber >= 0 &&
       !(gOrigFailedLocally && gOrigFailedLocally(self, gSelFailedLocally))) {
      const uint8_t *raw = (const uint8_t *)(__bridge const void *)self;
      const uint64_t tnum = *(const uint64_t *)(raw + gOffTraceNumber);
      if (tnum != 0 && nt01_fast_sched_has(tnum)) {
         gCbFastSched.fetch_add(1, std::memory_order_relaxed);
         gCbWaitSched.fetch_add(1, std::memory_order_relaxed);
         return;
      }
   }
   const uint64_t t0 = nt01_now_us();
   gOrigWaitScheduled(self, _cmd);
   const uint64_t t1 = nt01_now_us();
   gCbWaitSched.fetch_add(1, std::memory_order_relaxed);
   if (t1 > t0) gCbWaitSchedUs.fetch_add(t1 - t0, std::memory_order_relaxed);
}

static void *
nt01_cb_prof_worker(void *)
{
   bool sentThreads = false;
   uint64_t pCm = 0, pFn = 0, pFc = 0, pGc = 0, pFs = 0, pRc = 0, pDs = 0, pDc = 0;
   uint64_t pEnc = 0, pSub = 0, pRun = 0, pGpu = 0, pGap = 0, pDsUs = 0;
   uint64_t pWc = 0, pWcUs = 0, pWs = 0, pWsUs = 0;
   for (;;) {
      usleep(8000000);
      const uint64_t cm = gCbCommits.load(std::memory_order_relaxed);
      if (!sentThreads && gT2Recorded.load(std::memory_order_acquire) &&
          (gT3Recorded.load(std::memory_order_acquire) || cm >= 20)) {
         char tline[120];
         snprintf(tline, sizeof(tline), "CB_T t1=%s(%d/%d) t2=%d/%d->%d/%d t3=%s(%d/%d->%d/%d rc=%d)",
                  gT1Name, gT1Pol, gT1Pri, gT2OldPol, gT2OldPri, gT2NewPol, gT2NewPri,
                  gT3Name, gT3OldPol, gT3OldPri, gT3NewPol, gT3NewPri, gT3Rc);
         nt01_cb_send_note(tline);
         sentThreads = true;
      }
      const uint64_t dCm = cm - pCm;
      if (dCm == 0)
         continue;
      const uint64_t fn = gCbFinishes.load(std::memory_order_relaxed), dFn = fn - pFn; pFn = fn;
      const uint64_t fc = gCbFireCalls.load(std::memory_order_relaxed), dFc = fc - pFc; pFc = fc;
      const uint64_t gc = gCbGapCnt.load(std::memory_order_relaxed), dGc = gc - pGc; pGc = gc;
      const uint64_t fs = gCbFastSched.load(std::memory_order_relaxed), dFs = fs - pFs; pFs = fs;
      const uint64_t rc = gCbRunCalls.load(std::memory_order_relaxed), dRc = rc - pRc; pRc = rc;
      const uint64_t enc = gCbEncUs.load(std::memory_order_relaxed), dEnc = enc - pEnc; pEnc = enc;
      const uint64_t sub = gCbSubUs.load(std::memory_order_relaxed), dSub = sub - pSub; pSub = sub;
      const uint64_t run = gCbRunUs.load(std::memory_order_relaxed), dRun = run - pRun; pRun = run;
      const uint64_t gpu = gCbGpuUs.load(std::memory_order_relaxed), dGpu = gpu - pGpu; pGpu = gpu;
      const uint64_t gap = gCbGapUs.load(std::memory_order_relaxed), dGap = gap - pGap; pGap = gap;
      const uint64_t wc = gCbWaitComp.load(std::memory_order_relaxed), dWc = wc - pWc; pWc = wc;
      const uint64_t wcUs = gCbWaitCompUs.load(std::memory_order_relaxed), dWcUs = wcUs - pWcUs; pWcUs = wcUs;
      const uint64_t ws = gCbWaitSched.load(std::memory_order_relaxed), dWs = ws - pWs; pWs = ws;
      const uint64_t wsUs = gCbWaitSchedUs.load(std::memory_order_relaxed), dWsUs = wsUs - pWsUs; pWsUs = wsUs;
      const uint64_t ds = gCbDidSchedCalls.load(std::memory_order_relaxed), dDs = ds - pDs; pDs = ds;
      const uint64_t dsUs = gCbDidSchedUs.load(std::memory_order_relaxed), dDsUs = dsUs - pDsUs; pDsUs = dsUs;
      const uint64_t dc = gCbDarSubCalls.load(std::memory_order_relaxed), dDc = dc - pDc; pDc = dc;
      pCm = cm;
      char line[120];
      snprintf(line, sizeof(line),
               "CB_P cm=%llu ws=%llu(%llu)/%llums e=%llu r=%llu s=%llu ds=%llu dc=%llu gpu=%llu gap=%llu",
               (unsigned long long)dCm,
               (unsigned long long)dWs, (unsigned long long)dFs, (unsigned long long)(dWsUs / 1000ULL),
               (unsigned long long)(dEnc / dCm),
               (unsigned long long)(dRc ? dRun / dRc : 0ULL),
               (unsigned long long)(dFc ? dSub / dFc : 0ULL),
               (unsigned long long)(dDs ? dDsUs / dDs : 0ULL),
               (unsigned long long)dDc,
               (unsigned long long)(dFn ? dGpu / dFn : 0ULL),
               (unsigned long long)(dGc ? dGap / dGc : 0ULL));
      nt01_cb_send_note(line);
   }
   return nullptr;
}

__attribute__((constructor)) static void
nt01_install_metal_store_discard_hooks(void)
{
   if (nt01_boot_arg_set("nt01-keep-stores=1"))
      return;
   Class cbCls = objc_getClass("NBCommandBuffer");
   Class reCls = objc_getClass("NBRenderEncoder");
   if (!cbCls || !reCls)
      return;
   gSelSetBlendColor = @selector(setBlendColorRed:green:blue:alpha:);

   Method mRender = class_getInstanceMethod(cbCls, @selector(renderCommandEncoderWithDescriptor:));
   Method mBlend = class_getInstanceMethod(reCls, gSelSetBlendColor);
   Method mEnd = class_getInstanceMethod(reCls, @selector(endEncoding));
   if (!mRender || !mEnd)
      return;
   if (mBlend)
      gOrigSetBlendColor = (decltype(gOrigSetBlendColor))method_getImplementation(mBlend);

   gOrigRenderEncWithDesc = (decltype(gOrigRenderEncWithDesc))method_setImplementation(
      mRender, (IMP)nt01_swizzled_renderCommandEncoderWithDescriptor);
   gOrigEndEncoding = (decltype(gOrigEndEncoding))method_setImplementation(
      mEnd, (IMP)nt01_swizzled_endEncoding);

   Method mOwn = class_getInstanceMethod(cbCls, sel_registerName("own:"));
   Ivar ivTrace = class_getInstanceVariable(cbCls, "traceNumber");
   if (ivTrace)
      gOffTraceNumber = ivar_getOffset(ivTrace);
   if (mOwn && ivTrace && !nt01_boot_arg_set("nt01-no-own-mru=1")) {
      gOrigOwn = (decltype(gOrigOwn))method_setImplementation(mOwn, (IMP)nt01_swizzled_own);
   }

   const char *prog = getprogname();
   bool earlyInstalled = false;
   if (prog && !strcmp(prog, "backboardd")) {
      gIsBackboardd = true;
      gNoAdoptSched = nt01_boot_arg_set("nt01-no-adopt-sched=1");
      gEarlyCbEnabled = nt01_boot_arg_set("nt01-early-cb=1");
      gFastSchedEnabled = !nt01_boot_arg_set("nt01-fast-sched=0") && !nt01_boot_arg_set("nt01-sync-sched=1");
      if (!nt01_boot_arg_set("nt01-keep-surfset=1")) {
         gSelSetSurfaces = sel_registerName("setSurfaces:");
         if (Method mInit = class_getInstanceMethod(cbCls, @selector(init)); mInit && [cbCls instancesRespondToSelector:gSelSetSurfaces])
            gOrigCbInit = (decltype(gOrigCbInit))method_setImplementation(mInit, (IMP)nt01_swizzled_cb_init);
      }
      Ivar ivCreated = class_getInstanceVariable(cbCls, "createdUs");
      Ivar ivElig = class_getInstanceVariable(cbCls, "earlyEligible");
      Ivar ivWork = class_getInstanceVariable(cbCls, "encodedWork");
      if (ivCreated) gOffCreatedUs = ivar_getOffset(ivCreated);
      if (ivElig) gOffEarlyEligible = ivar_getOffset(ivElig);
      if (ivWork) gOffEncodedWork = ivar_getOffset(ivWork);

      gSelCompletedHandlers = sel_registerName("completedHandlers");
      gSelScheduledHandlers = sel_registerName("scheduledHandlers");
      gSelCommittedUs = sel_registerName("committedUs");
      gSelNativePres = sel_registerName("nativePresentation");
      gSelQueue = sel_registerName("queue");
      gSelCompletionQueue = sel_registerName("completionQueue");
      gSelFailedLocally = sel_registerName("failedLocally");

      if (Method mFail = class_getInstanceMethod(cbCls, gSelFailedLocally))
         gOrigFailedLocally = (decltype(gOrigFailedLocally))method_getImplementation(mFail);
      if (Method mCom = class_getInstanceMethod(cbCls, @selector(commit)))
         gOrigCommit = (decltype(gOrigCommit))method_setImplementation(mCom, (IMP)nt01_swizzled_commit);
      if (Method mSub = class_getInstanceMethod(cbCls, sel_registerName("submit")))
         gOrigSubmit = (decltype(gOrigSubmit))method_setImplementation(mSub, (IMP)nt01_swizzled_submit);
      if (Method mWc = class_getInstanceMethod(cbCls, @selector(waitUntilCompleted)))
         gOrigWaitCompleted = (decltype(gOrigWaitCompleted))method_setImplementation(mWc, (IMP)nt01_swizzled_waitCompleted);
      if (Method mWs = class_getInstanceMethod(cbCls, @selector(waitUntilScheduled)))
         gOrigWaitScheduled = (decltype(gOrigWaitScheduled))method_setImplementation(mWs, (IMP)nt01_swizzled_waitScheduled);

      Method mDidSched = class_getInstanceMethod(cbCls, sel_registerName("didSchedule"));
      Method mFire = class_getInstanceMethod(cbCls, sel_registerName("fireEarly"));
      Method mFin = class_getInstanceMethod(cbCls, sel_registerName("finish"));
      Method mStat = class_getInstanceMethod(cbCls, @selector(status));
      Method mCh = class_getInstanceMethod(cbCls, gSelCompletedHandlers);
      Method mQ = class_getInstanceMethod(cbCls, gSelQueue);
      if (ivTrace && ivWork && mFire && mFin && mStat && mCh && mQ) {
         if (gEarlyCbEnabled) {
            gEarlyPresSem = dispatch_semaphore_create(1);
            gEarlyAuxSem = dispatch_semaphore_create(1);
         }
         if (gEarlyCbEnabled || gFastSchedEnabled)
            gOrigStatus = (decltype(gOrigStatus))method_setImplementation(mStat, (IMP)nt01_swizzled_status);
         if (mDidSched && gFastSchedEnabled)
            gOrigDidSchedule = (decltype(gOrigDidSchedule))method_setImplementation(mDidSched, (IMP)nt01_swizzled_didSchedule);
         gOrigFinish = (decltype(gOrigFinish))method_setImplementation(mFin, (IMP)nt01_swizzled_finish);
         gOrigFireEarly = (decltype(gOrigFireEarly))method_setImplementation(mFire, (IMP)nt01_swizzled_fireEarly);
         gFastSchedActive = gFastSchedEnabled && (gOrigStatus != nullptr) && (gOrigFinish != nullptr) && (gOrigFireEarly != nullptr) && (gOffEarlyEligible >= 0);
         earlyInstalled = gEarlyCbEnabled || gFastSchedActive;
      }

      if (!nt01_boot_arg_set("nt01-cb-prof=0")) {
         pthread_t th;
         if (pthread_create(&th, nullptr, nt01_cb_prof_worker, nullptr) == 0)
            pthread_detach(th);
      }
   }

   SEL selCS = @selector(setColorStoreAction:atIndex:);
   if (Method m = class_getInstanceMethod(reCls, selCS)) {
      if (class_addMethod(reCls, selCS, (IMP)nt01_swizzled_setColorStoreAction, method_getTypeEncoding(m)))
         gOrigSetColorStore = nullptr;
      else
         gOrigSetColorStore = (decltype(gOrigSetColorStore))method_setImplementation(m, (IMP)nt01_swizzled_setColorStoreAction);
   } else {
      class_addMethod(reCls, selCS, (IMP)nt01_swizzled_setColorStoreAction, "v32@0:8Q16Q24");
   }

   SEL selDS = @selector(setDepthStoreAction:);
   if (Method m = class_getInstanceMethod(reCls, selDS)) {
      if (!class_addMethod(reCls, selDS, (IMP)nt01_swizzled_setDepthStoreAction, method_getTypeEncoding(m)))
         gOrigSetDepthStore = (decltype(gOrigSetDepthStore))method_setImplementation(m, (IMP)nt01_swizzled_setDepthStoreAction);
   } else {
      class_addMethod(reCls, selDS, (IMP)nt01_swizzled_setDepthStoreAction, "v24@0:8Q16");
   }

   SEL selSS = @selector(setStencilStoreAction:);
   if (Method m = class_getInstanceMethod(reCls, selSS)) {
      if (!class_addMethod(reCls, selSS, (IMP)nt01_swizzled_setStencilStoreAction, method_getTypeEncoding(m)))
         gOrigSetStencilStore = (decltype(gOrigSetStencilStore))method_setImplementation(m, (IMP)nt01_swizzled_setStencilStoreAction);
   } else {
      class_addMethod(reCls, selSS, (IMP)nt01_swizzled_setStencilStoreAction, "v24@0:8Q16");
   }

   class_addMethod(reCls, @selector(setColorStoreActionOptions:atIndex:), (IMP)nt01_noop_setColorStoreOptions, "v32@0:8Q16Q24");
   class_addMethod(reCls, @selector(setDepthStoreActionOptions:), (IMP)nt01_noop_setDsStoreOptions, "v24@0:8Q16");
   class_addMethod(reCls, @selector(setStencilStoreActionOptions:), (IMP)nt01_noop_setDsStoreOptions, "v24@0:8Q16");

   os_log(OS_LOG_DEFAULT, "TurnipNT01: installed hooks prog=%{public}s ownMru=%d early1=%d",
          prog ?: "?", mOwn != nullptr, (int)earlyInstalled);
}
"""
(OUT / "tu_nt01_objc.mm").write_text(objc_mm)

# Save unified diff (including new tu_nt01_objc.mm)
diff_txt = "".join(
    "".join(difflib.unified_diff(
        sources[n].splitlines(True), patched[n].splitlines(True),
        f"a/src/freedreno/vulkan/{n}", f"b/src/freedreno/vulkan/{n}"
    ))
    for n in ("tu_knl_darwin.cc", "tu_device.cc", "tu_cmd_buffer.cc", "tu_frame_diagnostic.h")
) + "".join(difflib.unified_diff(
    [], objc_mm.splitlines(True),
    "/dev/null", "b/src/freedreno/vulkan/tu_nt01_objc.mm"
))
(OUT / "nt01-turnip-perf.patch").write_text(diff_txt)

# 3. Compile modified .cc files + tu_nt01_objc.mm and link libvulkan_freedreno.dylib
cc_db = json.loads((BUILD / "compile_commands.json").read_text())
obj_replacements = {}
clang_bin = None
sdk_path = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
for name in ("tu_knl_darwin.cc", "tu_device.cc", "tu_cmd_buffer.cc"):
    entry = next(v for v in cc_db if v["file"].endswith("/" + name))
    args = shlex.split(entry["command"])
    clang_bin = args[0]
    orig_obj = args[args.index("-o") + 1]
    stem = Path(name).stem
    new_obj = OUT / f"{stem}.o"
    obj_replacements[orig_obj] = str(new_obj)
    args[args.index("-o") + 1] = str(new_obj)
    args[args.index("-MF") + 1] = str(OUT / f"{stem}.d")
    args[args.index("-MQ") + 1] = str(new_obj)
    args[args.index("-c") + 1] = str(OUT / name)
    args.insert(1, f"-I{OUT}")
    subprocess.run(args, cwd=BUILD, check=True)

objc_obj = OUT / "tu_nt01_objc.o"
subprocess.run([
    clang_bin, "-target", "arm64e-apple-ios27.0", "-isysroot", sdk_path,
    "-std=gnu++17", "-O2", "-fobjc-arc", "-fstack-protector-strong",
    "-x", "objective-c++", "-c", str(OUT / "tu_nt01_objc.mm"), "-o", str(objc_obj)
], check=True)

ninja = (BUILD / "build.ninja").read_text().splitlines()
target = "src/freedreno/vulkan/libvulkan_freedreno.dylib"
i = next(idx for idx, s in enumerate(ninja) if s.startswith("build " + target + ": cpp_LINKER "))
inputs = ninja[i].split(" cpp_LINKER ")[1].split(" | ")[0].split()
for k in obj_replacements:
    assert inputs.count(k) == 1, f"Missing {k}"
flags = shlex.split(ninja[i + 1].split("LINK_ARGS = ")[1])
turnip_out = OUT / "libvulkan_freedreno.dylib"
link = [clang_bin, "-o", str(turnip_out)] + [obj_replacements.get(s, s) for s in inputs] + [str(objc_obj), "-lobjc"] + flags
assert not any("map," in f or "dependency_info" in f for f in link)
subprocess.run(link, cwd=BUILD, check=True)
subprocess.run(["strip", "-x", str(turnip_out)], check=True)
subprocess.run(["python3", str(KIMI / "scripts/macho-self-bind-weak-imports.py"), str(turnip_out)], check=True)
subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", "--identifier", "org.blu-sharky.turnip", str(turnip_out)], check=True)
t_det = subprocess.run(["codesign", "--display", "--verbose=4", str(turnip_out)], capture_output=True, text=True, check=True).stderr
turnip_cdhash = re.search(r"^CDHash=([a-f0-9]{40})$", t_det, re.M)[1]
assert re.search(r"^Page size=4096$", t_det, re.M)
print("turnip_cdhash:", turnip_cdhash)

# 4. Unpack base.gpuaddon (keeping its proven Dec 3 NativeAdrenoMetal binary untouched!), update Turnip + re-sign, repack gpuaddon.bin
raw = (OUT / "base.gpuaddon").read_bytes()
magic, cnt, zero, total = struct.unpack_from("<8sIIQ", raw, 0)
assert magic == b"NGPUADD2"
off = 24
entries = []
bundle_dir = OUT / "NativeAdrenoMetal.bundle"
shutil.rmtree(bundle_dir, ignore_errors=True)
for _ in range(cnt):
    plen, mode, sz, csz = struct.unpack_from("<IIQQ", raw, off); off += 24
    name = raw[off:off + plen - 1].decode(); off += (plen + 7) & ~7
    cdata = raw[off:off + csz]; off += (csz + 7) & ~7
    entries.append((name, mode, zlib.decompress(cdata)))
    if name.startswith("addons/NativeAdrenoMetal.bundle/"):
        rel = name[len("addons/NativeAdrenoMetal.bundle/"):]
        dest = bundle_dir / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(entries[-1][2])
        os.chmod(dest, mode)

shutil.copyfile(turnip_out, bundle_dir / "libvulkan_freedreno.dylib")
os.chmod(bundle_dir / "libvulkan_freedreno.dylib", 0o755)
subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", "--identifier", "org.blu-sharky.NativeAdrenoMetal", str(bundle_dir)], check=True)
subprocess.run(["codesign", "--verify", "--strict", str(bundle_dir)], check=True)
b_det = subprocess.run(["codesign", "--display", "--verbose=4", str(bundle_dir)], capture_output=True, text=True, check=True).stderr
bundle_cdhash = re.search(r"^CDHash=([a-f0-9]{40})$", b_det, re.M)[1]
assert re.search(r"^Page size=4096$", b_det, re.M)
print("bundle_cdhash:", bundle_cdhash)

new_bundle_files = {}
for p in sorted(bundle_dir.rglob("*")):
    if p.is_file():
        rel = p.relative_to(bundle_dir).as_posix()
        mode = 0o755 if p.name in ("NativeAdrenoMetal", "libvulkan_freedreno.dylib") else 0o644
        new_bundle_files["addons/NativeAdrenoMetal.bundle/" + rel] = (mode, p.read_bytes())

pad = lambda d: d + bytes(-len(d) % 8)
out_entries = []
seen = set()
for name, mode, data in entries:
    if name in new_bundle_files:
        m, d = new_bundle_files[name]
        out_entries.append((name, m, d))
        seen.add(name)
    elif not name.startswith("addons/NativeAdrenoMetal.bundle/"):
        out_entries.append((name, mode, data))
for name, (m, d) in new_bundle_files.items():
    if name not in seen:
        out_entries.append((name, m, d))

body = b""
for name, mode, data in out_entries:
    enc = name.encode() + b"\0"
    packed = zlib.compress(data, 9)
    body += struct.pack("<IIQQ", len(enc), mode, len(data), len(packed)) + pad(enc) + pad(packed)
addon_blob = b"NGPUADD2" + struct.pack("<IIQ", len(out_entries), 0, 24 + len(body)) + body
(OUT / "gpuaddon.bin").write_bytes(addon_blob)
print("gpuaddon.bin sha256:", hashlib.sha256(addon_blob).hexdigest(), "size:", len(addon_blob), "files:", len(out_entries))

# 5. Append both CDHashes to base.trustcache
tc_out = OUT / "trustcache.bin"
subprocess.run(["python3", str(KIMI / "scripts/trust-append-module.py"), str(OUT / "base.trustcache"), str(tc_out), bundle_cdhash, turnip_cdhash], check=True)
print("trustcache.bin sha256:", hashlib.sha256(tc_out.read_bytes()).hexdigest())
