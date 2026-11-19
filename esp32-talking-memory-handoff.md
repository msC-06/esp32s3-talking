# ESP32-S3 对话掌机 · 内存优化改动交接文档

| 项 | 内容 |
| --- | --- |
| 生成日期 | 2026-11-15 |
| 目标工程 | `E:/esp32s3_v555/esp32-talking`（ESP32-S3-WROOM-1-N16R8，16 MB Flash + 8 MB Octal PSRAM） |
| 构建环境 | 实际构建 IDF：`E:/espidf_v5.5.5/.espressif/v5.5.5/esp-idf`（来自 `build/project_description.json`）。注意当前 shell 的 `$IDF_PATH` 指向 `D:/esp/v5.1.4/esp-idf`，**与本工程无关**，交接时以 5.5.5 为准 |
| 改动范围 | P0 全部（1 / 2 / 3 / 4）+ P1 第 7、8 项；**不含** P1-5（LVGL 池调小）、P1-6（TLS 动态缓冲）、P1-9（malloc 阈值）、P2 全部 |
| 文档位置 | 按上一轮「工作区文件只读」约束，本文件放在工作区**外**的父目录。如需纳入仓库，请复制到 `<workspace>/docs/` 后提交 |
| 工作区状态 | 本次及上一轮均未修改工作区内任何文件；以下均为待实施的改动说明 |

---

## 0. 交接摘要

**核心判断**：瓶颈在内部 DRAM，不在 PSRAM。链接产物实测 `dram0_0_seg` = 333.8 KB，静态占用 207.9 KB，堆上限仅 **125.8 KB**；PSRAM 可用堆约 6.3 MB（`log.txt` 实机空闲 6.03 MB）。因此本次所有改动的共同目标是**把内部 RAM 中的静态量和运行时分配挪到 PSRAM**，抬高 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)`，而不是压缩 PSRAM。

| 编号 | 改动 | 预计释放 | 类型 | 风险 |
| --- | --- | --- | --- | --- |
| P0-1 | 对话历史正文改 PSRAM 分配 | 最多 20 KB（随对话轮数增长） | 内部堆，运行时 | 低 |
| P0-2 | app 层非 DMA 静态缓冲加 `EXT_RAM_BSS_ATTR` | 约 16 KB | 内部 DRAM 静态 → 堆上限 | 低 |
| P0-3 | ASR base64 分块缓冲改 PSRAM 静态区 | 4 KB（上传峰值时刻） | 内部堆，运行时 | 低 |
| P0-4 | 打字机改 `lv_label_set_text_static` + 独立显示缓冲 | 不直接释放，消除打字期每 100 ms 的 LVGL 池分配/碎片 | 行为优化 | **中**（有缓冲复用陷阱，见 §5） |
| P1-7 | 低优先级任务栈放 PSRAM | 15 KB（标准版）/ 20 KB（含 app_wifi） | 内部堆，运行时 | 中（Flash 写期间 PSRAM 访问） |
| P1-8 | WiFi / LWIP 配置裁剪 | 10~20 KB 内部 RAM + 固件体积 | sdkconfig | 中高（影响 640 KB 上传） |

**预期量级**：P0 静态项把堆上限从 125.8 KB 抬到约 142 KB；叠加运行时释放与 P1，实机内部空闲有望从 `log.txt` 记录的 63 KB 提升到 100~130 KB 区间。以上为估计值，每项必须按 §8 打点实测。

---

## 1. 基线数据（复核用）

来源：`build/empty_proj.elf` 段头、`build/empty_proj.map`。

| 段 | 起始 | 大小 | 说明 |
| --- | --- | --- | --- |
| `dram0_0_seg` | `0x3fc88000` | `0x53700` = 333.8 KB | 内部 DRAM 总段 |
| `.dram0.dummy` | `0x3fc88000` | 95.5 KB | ROM/系统保留，不可作堆 |
| `.dram0.data` | `0x3fc9fe00` | 22.6 KB | 静态数据 |
| `.dram0.bss` | `0x3fca5860` | 89.8 KB | 内含 **LVGL 池 64 KB**（map 第 52092 行 `lv_mem_core_builtin.c.obj`，占 .bss 71%） |
| **堆上限** | — | **125.8 KB** | 333.8 − 95.5 − 22.6 − 89.8 |
| `.ext_ram.bss` | `0x3c190000` | 74.1 KB | app 大缓冲约 55 KB + IDF `net80211/lwip/wpa` 的 .bss 约 15 KB |
| PSRAM 前 1.6 MB | `0x3c000020` | 1.6 MB | `CONFIG_SPIRAM_RODATA=y` + `XIP_FROM_PSRAM=y` 占用，不可作堆 |

`.su` 审计最大栈帧 560 B（`llm_execute_tools`），栈帧本身无问题。任务栈合计 38.9 KB（`app_net` 8K、`app_wifi` 5K、`app_key` 5K、`app_audio` 5K、`app_power` 8K、`app_mem` 4K、`app_time` 3K）、队列约 14 KB、对话历史最多 20 KB，均从内部堆出。

**已生效且必须保留的措施**：`app.c:86` 的 `cJSON_InitHooks()` 把 JSON 树放 PSRAM；`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` 把 IDF 协议栈 .bss 搬离内部 RAM（关掉约 +50 KB 内部占用）；`EXT_RAM_BSS_ATTR` 的大缓冲布局。

---

## 2. 通用约定（所有改动适用）

1. `EXT_RAM_BSS_ATTR` 来自 `esp_attr.h`。本次涉及的 `app_key.c`、`app_chat_ui.c`、`app_http.c`、`app_settings.c`、`app_wifi.c`、`app_wifi_ui.c`、`app_wifi_store.c`、`app_web_search.c`、`app_chat_history.c` **均未包含该头文件**，需新增 `#include "esp_attr.h"`；`app_llm.c`、`app_asr.c` 已包含。
2. 属性写法保持工程现有风格：`EXT_RAM_BSS_ATTR static char xxx[N];`（属性在 `static` 前）。若 `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` 关闭，属性退化为空，代码仍可编译，只是缓冲回到内部 RAM。
3. **DMA 红线（不可越界）**：以下缓冲必须留在内部 RAM，不得加属性，理由见 README 第九节「SDMMC 在 S3 上不做 cache 回写」：
   - `app_settings.c:100-101` 的 `s_write_text` / `s_read_buf`（TF 卡 `open/read/write` 的目标缓冲）；
   - `audio_recorder.c:36` 的 `s_raw`（I2S 实时采集）；
   - `lcd.c` 的行缓冲 / 图片缓冲、`sdcard.c` 的自检扇区缓冲；
   - `app_wifi.c:87` 的 `s_ap_raw[20]`（`net_scan` 原始结果，由 WiFi 驱动写入；保守起见保留内部 RAM）。
4. `CONFIG_FATFS_ALLOC_PREFER_EXTRAM=n` **保持关闭**；`CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384` 不下调（服务端可能发 16 KB 记录）。
5. 缩小或搬移任何文本缓冲时，`app_utf8_char_bytes()` 的字符边界截断逻辑（`bus_copy_text`、`ui_type_push`、`app_chat_history_add`、`ws_append`）一处都不能删，否则 JSON 请求体会被服务端判 `400 Invalid UTF-8`。
6. `free()` 同时能释放内部堆与 PSRAM 指针，因此 P0-1 只改分配侧即可；但**不要把 `heap_caps_malloc` 的返回值交给 `vPortFree`**，统一用 `free()`。
7. 每个改动单独一次 `idf.py build` + 烧写 + 打点，建议每步一个 commit，便于逐项 revert。

---

## 3. P0-1　对话历史正文改 PSRAM

**目标**：`app_chat_history.c` 用 `pvPortMalloc` 存每条历史正文，20 条 × 1 KB = 20 KB 内部堆**长期驻留**。历史正文只在 `app_chat_history_to_json()` 组请求体时读一次，放 PSRAM 无性能代价。

**文件**：`components/app/app_chat_history.c`

```diff
 #include <string.h>
+#include <stdlib.h>              /* free() */
+#include "esp_heap_caps.h"       /* heap_caps_malloc / MALLOC_CAP_SPIRAM */
@@
     if (s_msgs[index].content != NULL) {
-        vPortFree(s_msgs[index].content);
+        free(s_msgs[index].content);
         s_msgs[index].content = NULL;
     }
@@
     for (int i = 0; i < s_count; i++) {
         if (s_msgs[i].content != NULL) {
-            vPortFree(s_msgs[i].content);
+            free(s_msgs[i].content);
         }
     }
@@
-    char *copy = (char *)pvPortMalloc(len + 1);
+    /* 历史正文放 PSRAM：它是长期驻留量，且只在组请求体时读一次 */
+    char *copy = (char *)heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
+    if (copy == NULL) {
+        copy = (char *)pvPortMalloc(len + 1);   /* PSRAM 异常时才退回内部堆 */
+    }
     if (copy == NULL) { ... }
```

**注意**：三处 `vPortFree` 都要换成 `free`（`history_drop`、`app_chat_history_clear`，以及 `app_chat_history_add` 失败路径若有）。`s_msgs[]` 本身只有约 400 B，保留内部 RAM 即可。

**验收**：连续对话 10 轮以上，`app_mem_log("第10轮")` 的内部空闲不应随轮数线性下降；历史内容仍能完整带入下一轮请求（看 `chat_his: 历史预算 ... 只带最近 N/N 条` 日志）。

---

## 4. P0-2　app 层静态缓冲搬 PSRAM

**目标**：把仍在内部 DRAM 的非 DMA 静态缓冲挪到 `.ext_ram.bss`，静态占用下降 = 堆上限等量上升。所有缓冲保持 `static`，因此 README 12.3 的「避免大数组落在小栈上」结论不变。

**统一动作**：每个文件顶部加 `#include "esp_attr.h"`，然后按下表把声明改为 `EXT_RAM_BSS_ATTR static ...`。

| 文件 | 建议搬移的符号 | 约大小 | 备注 |
| --- | --- | --- | --- |
| `app_key.c:49` | `s_rx_msg`（`app_text_msg_t`） | 2.0 KB | 仅 `app_key_task` 使用 |
| `app_chat_ui.c:91,98,102` | `s_bubble_text`、`s_rx_msg`、`s_type_target` | 3.0 KB | 另新增 `s_type_display`（见 §5），同样放 PSRAM |
| `app_http.c:24` | `s_sse_line[1024]` | 1.0 KB | SSE 逐字节写，量小；若担心 PSRAM 逐字节访问，可保留 |
| `app_settings.c:102-107` | `s_first_line`、`s_escape_buf`、`s_hex_buf`、`s_dir_path`、`s_selftest_report`、`s_probe_report` | 1.8 KB | **仅诊断/日志缓冲**；`s_write_text`、`s_read_buf` 必须保留内部 RAM |
| `app_wifi.c:74,75,88,89` | `s_scan_list`、`s_scan_build`、`s_cands`、`s_creds` | 约 3.2 KB | `s_ap_raw` 保留内部 RAM |
| `app_wifi_ui.c:77,89,91,92` | `s_aps`、`s_saved_pw`、`s_text`、`s_pwd_ssid` | 约 1.1 KB | 由 `app_wifi_scan_snapshot()` 在互斥锁内整体拷贝，PSRAM 可访问 |
| `app_wifi_store.c:47` | `s_list[APP_WIFI_STORE_MAX]` | 1.0 KB | 内存名单，读写有互斥锁 |
| `app_llm.c:105` | `s_stream`（含 2×768 B 工具参数） | 1.8 KB | 网络任务串行使用 |
| `app_web_search.c:121` | `s_head[1024]`（函数内 `static`） | 1.0 KB | 仅响应 dump 用，**可选**；函数内 static 加属性语法有效 |

**示例 diff**（以 `app_key.c` 为例，其余同构）：

```diff
 #include "esp_log.h"
+#include "esp_attr.h"            /* EXT_RAM_BSS_ATTR */
@@
-static app_text_msg_t     s_rx_msg;
+EXT_RAM_BSS_ATTR static app_text_msg_t s_rx_msg;
```

**验收**：重新构建后执行

```bash
python -c "d=open('build/empty_proj.bin','rb').read(); print('ok')"   # 仅确认产物生成
grep -a -E "^.dram0.bss|^.ext_ram.bss" build/empty_proj.map | head -4
```

期望 `.dram0.bss` 减小约 16 KB、`.ext_ram.bss` 等量增大；`app_mem_log("启动基线")` 的「内部空闲 / 最大块」同步上升。功能回归：WiFi 列表弹窗、密码输入、NVS 名单自动重连、TF 卡设置读写自检（重点验证第 3 条 DMA 红线未被破坏）。

---

## 5. P0-3　ASR base64 分块缓冲改 PSRAM 静态区

**目标**：`app_asr.c:312` 每次识别 `malloc(4104)`，这 4 KB 恰好与 TLS 握手、上传峰值重叠。改为文件级静态 PSRAM 缓冲，一次都不分配/释放。

**文件**：`components/app/app_asr.c`（已含 `esp_attr.h`）

```diff
 EXT_RAM_BSS_ATTR static char s_asr_resp[APP_ASR_RESP_BUF_SIZE];
+
+/** base64 分块编码缓冲：3072 字节输入 -> 4096 字节输出，纯 CPU 数据，不参与 DMA */
+EXT_RAM_BSS_ATTR static unsigned char s_b64[(APP_ASR_B64_CHUNK / 3U) * 4U + 8U];
@@
-    const size_t b64_cap = (APP_ASR_B64_CHUNK / 3U) * 4U + 8U;
-    unsigned char *b64 = (unsigned char *)malloc(b64_cap);
-    if (b64 == NULL) {
-        return ESP_ERR_NO_MEM;
-    }
+    const size_t   b64_cap = sizeof(s_b64);
+    unsigned char *b64     = s_b64;      /* 静态 PSRAM，无需分配与释放 */
@@
-    free(b64);
     return err;
```

**注意**：第 437 行是唯一一处 `free(b64)`，必须删掉；函数内的 early-return 路径不再需要释放动作，反而少了一处泄漏风险。确认 `asr_write_all()` 是同步拷贝/发送，不会在返回后异步读 `b64`（当前实现是 `esp_http_client_write`，同步）。

**验收**：15 秒满录音上传成功，`app_mem_log_brief("ASR 上传前")` 与 `"ASR 上传后"` 的内部空闲差值缩小约 4 KB；无 `识别失败` / `Poll timeout` 日志。

---

## 6. P0-4　打字机改静态文本（含必须处理的两个陷阱）

**目标**：`ui_type_render()` 每 100 ms 调一次 `lv_label_set_text()`，LVGL 9 的 `set_text_internal()` 会 `lv_free` 旧文本再 `lv_malloc` 新文本（长度逐字增长），在 64 KB LVGL 池里产生高频分配与碎片。改为静态文本后，打字期间 LVGL 池零分配。

### ⚠️ 陷阱一：不能简单地把 `set_text` 换成 `set_text_static`

现有代码靠「临时把 `s_type_target[s_type_shown]` 置 `\0`，刷完恢复」来显示前缀。若直接 `lv_label_set_text_static(label, s_type_target)`，label 只存指针；render 结束后恢复 `save`，label 在后续重绘时会一直读到 `s_type_target[s_type_len]` 的 `\0`，**把还没打的字全部提前显示**，打字机失效。

**正确做法**：引入独立的 `s_type_display` 缓冲，render 时把前缀 memcpy 进去并置 `\0`，label 持有这个稳定缓冲的指针；不再改写 `s_type_target`。

### ⚠️ 陷阱二：消息收尾必须把静态指针转成动态副本

`s_type_display` 会被下一条 AI 消息复用。若在 `ui_type_finish()` 里只是 `s_type_label = NULL`，旧气泡的 label 仍指向 `s_type_display`，下一条消息开始后**旧气泡文字会被改写**。已核实 LVGL 9 的 `set_text_internal()` 在 `label->static_txt == 1` 时不会 `lv_free` 静态指针，而是新建缓冲复制内容，因此收尾时用 `lv_label_set_text()` 覆盖一次是安全的。

**文件**：`components/app/app_chat_ui.c`

```diff
 static char      s_type_target[APP_CHAT_BUBBLE_TEXT_MAX];  /*!< 目标全文（UTF-8） */
+/** label 实际持有的显示缓冲：内容 = s_type_target 的前缀，末尾恒为 '\0' */
+EXT_RAM_BSS_ATTR static char s_type_display[APP_CHAT_BUBBLE_TEXT_MAX];
@@
 static void ui_type_render(void)
 {
     if (s_type_label == NULL) {
         return;
     }
-
-    char save = s_type_target[s_type_shown];
-    s_type_target[s_type_shown] = '\0';
-    lv_label_set_text(s_type_label, s_type_target);
-    s_type_target[s_type_shown] = save;
+
+    size_t n = s_type_shown;
+    if (n >= sizeof(s_type_display)) {
+        n = sizeof(s_type_display) - 1;
+    }
+    memcpy(s_type_display, s_type_target, n);
+    s_type_display[n] = '\0';
+    lv_label_set_text_static(s_type_label, s_type_display);
 
     /* 文字长到需要换行时切换一次排版（只切一次，避免每帧抖动） */
-    if (!s_type_wrapped && app_text_display_width(s_type_target) > APP_CHAT_BUBBLE_MAX_W) {
+    if (!s_type_wrapped && app_text_display_width(s_type_display) > APP_CHAT_BUBBLE_MAX_W) {
         lv_label_set_long_mode(s_type_label, LV_LABEL_LONG_MODE_WRAP);
         lv_obj_set_width(s_type_label, APP_CHAT_BUBBLE_MAX_W);
         s_type_wrapped = true;
     }
@@
 static void ui_type_finish(void)
 {
     if (!s_type_active) return;
     if (s_type_shown < s_type_len) {
         s_type_shown = s_type_len;
         ui_type_ensure_bubble();
         ui_type_render();
     }
+
+    /* 关键：把 label 的静态指针换成 LVGL 池里的独立副本，
+     * 否则下一条消息复用 s_type_display 时会改写本条已显示完的气泡 */
+    if (s_type_label != NULL) {
+        lv_label_set_text(s_type_label, s_type_display);
+    }
 
     s_type_active = false;
@@
 static void ui_type_begin(void)
 {
     if (s_type_active) return;
+    /* 防御：上一条若因异常没走 ui_type_finish，先固化它的文本 */
+    if (s_type_label != NULL) {
+        lv_label_set_text(s_type_label, s_type_display);
+    }
     s_type_len = 0;
```

**其它重置路径**：`ui_drop_oldest_row()`（约 139 行）与清屏路径（约 1379 行）会 `lv_obj_delete()` 销毁 label 对象；LVGL 对 `static_txt=1` 的 label 不会 `free` 静态缓冲，因此无需额外处理。`ui_create_bubble("")` 建 label 时是动态空串，首次 `lv_label_set_text_static()` 会先释放它（已核实 `lv_label.c:171`）。

**验收**：① 打字过程中文字逐字出现、不提前显示全文；② 连续两轮对话后，第一条 AI 气泡的文字保持不变、不被第二轮覆盖；③ `app_mem_log("打字中")` 的 `LVGL池 %` 在 10 秒打字过程中基本不增长（`碎片 %` 不劣化）；④ `APP_CHAT_TYPING_TIMEOUT_MS` 兜底路径仍能回待机。

**若不想引入静态文本生命周期管理**：可把本项降级为「不改」——它不直接释放内部 RAM，只是减少碎片。但用户要求 P0 全部，故给出完整实现。

---

## 7. P1-7　低优先级任务栈放 PSRAM

**前提已满足**：`CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`、`CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y`、`CONFIG_FREERTOS_SUPPORT_STATIC_ALLOCATION=y`；IDF 5.5.5 的 `freertos/idf_additions.h:284` 提供 `xTaskCreatePinnedToCoreWithCaps()`，其 `usStackDepth` **以字节为单位**（与现有 `xTaskCreatePinnedToCore` 一致，直接沿用 `APP_*_TASK_STACK` 宏）。TCB 始终在内部 RAM。

**建议范围（标准版 15 KB）**：`app_power` 8K、`app_mem` 4K、`app_time` 3K。`app_wifi` 5K 与 WiFi 驱动交互频繁，列为**可选的第二批**。`app_audio`（I2S 实时）、`app_net`（TLS/JSON 密集）、`app_key`（esp_timer 链路）、LVGL 任务、IDLE 任务一律保留内部栈。

### 7.1 `app.c`：给 `create_task()` 增加 caps 参数

```diff
 #include "freertos/FreeRTOS.h"
 #include "freertos/task.h"
+#include "freertos/idf_additions.h"     /* xTaskCreatePinnedToCoreWithCaps */
+#include "esp_heap_caps.h"
@@
 static esp_err_t create_task(TaskFunction_t fn, const char *name,
-                             uint32_t stack, UBaseType_t prio, BaseType_t core)
+                             uint32_t stack, UBaseType_t prio, BaseType_t core,
+                             UBaseType_t caps)
 {
-    if (xTaskCreatePinnedToCore(fn, name, stack, NULL, prio, NULL, core) != pdPASS) {
+    BaseType_t ok = (caps != 0)
+        ? xTaskCreatePinnedToCoreWithCaps(fn, name, stack, NULL, prio, NULL, core, caps)
+        : xTaskCreatePinnedToCore(fn, name, stack, NULL, prio, NULL, core);
+    if (ok != pdPASS) {
         ESP_LOGE(TAG, "任务 %s 创建失败（内存不足？）", name);
         return ESP_ERR_NO_MEM;
     }
-    ESP_LOGI(TAG, "任务 %-9s 已创建 -> Core %d，优先级 %d，栈 %u 字节",
-             name, (int)core, (int)prio, (unsigned)stack);
+    ESP_LOGI(TAG, "任务 %-9s 已创建 -> Core %d，优先级 %d，栈 %u 字节（%s）",
+             name, (int)core, (int)prio, (unsigned)stack,
+             caps ? "PSRAM" : "内部 RAM");
@@
-#define APP_CREATE_TASK(fn, name, stack, prio, core)                          \
+#define APP_CREATE_TASK(fn, name, stack, prio, core, caps)                     \
     do {                                                                      \
-        if (create_task((fn), (name), (stack), (prio), (core)) != ESP_OK) {   \
+        if (create_task((fn), (name), (stack), (prio), (core), (caps)) != ESP_OK) { \
             task_err = ESP_FAIL;                                              \
         }                                                                     \
     } while (0)
```

调用处相应补参数（前四个传 `0`，`app_power` 传 PSRAM）：

```diff
-    APP_CREATE_TASK(app_wifi_task, "app_wifi", APP_WIFI_TASK_STACK, APP_WIFI_TASK_PRIO, APP_CPU_NET_CORE);
+    APP_CREATE_TASK(app_wifi_task, "app_wifi", APP_WIFI_TASK_STACK, APP_WIFI_TASK_PRIO, APP_CPU_NET_CORE, 0);
     /* app_net / app_key / app_audio 同样补 0 */
-    APP_CREATE_TASK(app_power_task, "app_power", APP_POWER_TASK_STACK, APP_POWER_TASK_PRIO, APP_POWER_TASK_CORE);
+    APP_CREATE_TASK(app_power_task, "app_power", APP_POWER_TASK_STACK, APP_POWER_TASK_PRIO,
+                    APP_POWER_TASK_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
```

### 7.2 `app_mem.c` / `app_time.c`：两处直接创建的任务

这两个文件不经过 `create_task()`，需各自加 `#include "freertos/idf_additions.h"`、`#include "esp_heap_caps.h"`，并把 `xTaskCreatePinnedToCore(...)` 换成 `xTaskCreatePinnedToCoreWithCaps(...)`，末尾追加 `MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT`（`app_mem.c:290`、`app_time.c:130`）。参数顺序与返回值判断保持原样。

### 7.3 风险与验证

- **主要风险**：Flash 写操作期间 IDF 会短暂关闭 cache，PSRAM 上的栈/代码不可访问。本工程已启用 `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`（代码部分在 PSRAM），风险并非新增，但任务栈放 PSRAM 会放大暴露面。
- **必测场景**：① 点【确认】保存背光（同时写 TF 卡 + NVS）；② TF 卡拔插后写设置；③ `sdcard_selftest()` 裸扇区自检路径；④ 自动省电唤醒恢复（会重建 SPI 面板）；⑤ `idf.py flash` 后的首次启动。任一场景出现 `InstrFetchProhibited` / `LoadProhibited` / 看门狗复位，立即回退本项。
- **观察指标**：`app_mem_log()` 打印的 `app_power/app_mem/app_time` 栈剩余量应仍 >1 KB（`app_power` 原日志余量 5956 B）；`app_mem` 的空闲钩子仍在 IDLE 任务（内部栈）里跑，不受影响。
- **回退**：把对应 `caps` 改回 `0` 即恢复原行为，无需改其它代码。

---

## 8. P1-8　WiFi / LWIP 配置裁剪

### 8.1 ⚠️ 生效流程（最容易踩的坑）

本工程 `sdkconfig` **已存在**，IDF 以 `sdkconfig` 为准；`sdkconfig.defaults` 只在首次生成 `sdkconfig` 时提供默认值。**只改 `sdkconfig.defaults` 不会生效**。正确顺序：

1. 备份 `sdkconfig` 与 `sdkconfig.defaults`；
2. 用 `idf.py menuconfig` 逐项修改（或两份文件同步编辑对应行）；
3. `idf.py reconfigure && idf.py build`，确认 `build/config/sdkconfig.h` 里的值已变；
4. 用 `idf.py save-defconfig` 回写 `sdkconfig.defaults` 前，先检查它会覆盖掉文件里现有的中文注释（README 第九节的长注释），必要时手工合并回去；
5. **必须重新 `idf.py build` + `flash`**，旧固件不会因改配置自动变化。

### 8.2 批次 A：功能无损（建议先做）

| 配置项 | 现值 | 建议 | 理由 / 风险 |
| --- | --- | --- | --- |
| `CONFIG_ESP_WIFI_SOFTAP_SUPPORT` | y | **n** | 本工程只做 STA |
| `CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT` | y | **n** | 家用 WPA2-PSK，不需要 802.1X |
| `CONFIG_LWIP_DHCPS` | y | **n** | 设备不做热点，无需 DHCP server |
| `CONFIG_LWIP_IPV6` | y | **n** | 三个云端接口与 SNTP 均走 IPv4；关闭可省 IPv6 相关静态池 |
| `CONFIG_LWIP_MAX_SOCKETS` | 10 | **6** | ASR / LLM / Tavily 串行，同时最多 1 条 HTTPS + SNTP/DNS |

收益以 Flash 体积和几 KB 静态 RAM 为主，功能风险低。注意关闭 IPv6 后核对 `CONFIG_LWIP_DNS_MAX_SERVERS` 与备用 DNS（`223.5.5.5`）仍生效。

### 8.3 批次 B：影响吞吐，必须逐项实测

| 配置项 | 现值 | 建议 | 风险 |
| --- | --- | --- | --- |
| `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM` | 10 | **6** | 静态 RX 缓冲约每条 1.6 KB，省约 6 KB；突发接收能力下降 |
| `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM` | 32 | **16** | 高吞吐时丢包 |
| `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM` | 32 | **16** | **上传排队变浅**，640 KB base64 上传可能变慢 |
| `CONFIG_ESP_WIFI_RX_BA_WIN` | 6 | **3** | AMPDU 接收窗口减小 |
| `CONFIG_LWIP_TCP_SND_BUF_DEFAULT` | 5760 | **2880** | 可选，进一步压发送缓冲 |
| `CONFIG_ESP_WIFI_MGMT_SBUF_NUM` | 32 | 8（可选） | 收益小，影响扫描/管理帧，建议最后再动 |

**保持不动**：`CONFIG_ESP_WIFI_TX_BA_WIN=6`（保上传吞吐）、`CONFIG_ESP_WIFI_STATIC_RX_MGMT_BUFFER=y`、WPA3 相关项（README 第十节记录过 WPA3 路由器的兼容性问题，关闭虽能省代码但可能降低连接成功率）、`CONFIG_MBEDTLS_SSL_*`、备用 DNS。

**验收（硬性）**：修改后必须跑通 ① 15 秒满录音 → 百度 ASR 返回文本、② DeepSeek SSE 流式回复完整不缺字、③ 两轮工具搜索（Tavily）追问、④ 掉线后 30 秒自动重连。若出现 `上传卡 20 秒 / Poll timeout`、`getaddrinfo() returns 202`、`reason=4` 被 AP 踢下线，按「DYNAMIC_TX → STATIC_RX → BA_WIN」的顺序逐项回退，定位是哪一项引起的。

---

## 9. 实施顺序与验收清单

**顺序（每步独立编译、烧写、打点）**：

1. P0-1（单文件，收益最大）→ 2. P0-3（单文件）→ 3. P0-2（按表逐文件，每 2~3 个文件一批）→ 4. P0-4（行为改动，单独一批，重点回归气泡覆盖）→ 5. P1-7 标准版（3 个任务）→ 6. P1-8 批次 A → 7. P1-8 批次 B（逐项）→ 8. 可选：`app_wifi` 栈 / 批次 B 剩余项。

**四个必打点场景**（用现成的 `app_mem_log()` / `app_mem_log_brief()` / `app_mem_peak_begin()` · `app_mem_peak_end()`）：

| 场景 | 关注指标 | 判定 |
| --- | --- | --- |
| 启动基线 | 内部空闲、最大块、LVGL 池占用率 | 内部空闲与最大块逐版本单调上升 |
| 15 秒录音上传 | 上传前后内部空闲差、峰值水位 | 无 `Poll timeout`；峰值最低点比基线高 |
| SSE 流式 + 两轮工具搜索 | 历史最低水位、聊天队列是否丢增量 | 无 `聊天队列持续满，丢了 N 字节` |
| WiFi 键盘弹窗 / 打字中 | LVGL 池占用率与碎片率 | 打字期间占用率不持续增长 |

**回归用例**：中文 UTF-8 截断（长回复、中英混排）、打字机逐字 + 两条消息气泡互不覆盖、状态行/弹窗模态、GPIO0 录音键、掉线重连、TF 卡设置读写回读自检（验证 DMA 红线）、自动省电唤醒重建面板、SNTP 对时。

**辅助校验命令**：

```bash
# 段大小变化（改前/改后对比）
grep -a -E "^\.dram0.bss|^\.ext_ram.bss|^\.dram0.data" build/empty_proj.map | head -4
# 栈帧审计（不应出现新的几百字节以上帧）
find build -name "*.su" -print0 | xargs -0 awk -F'\t' 'NF>=3 {print $2, $1}' | sort -rn | head -10
# 运行时内存日志
grep -a "APP_MEM" <串口日志>
```

---

## 10. 不可触碰清单与已知风险汇总

| 类别 | 内容 |
| --- | --- |
| 配置红线 | `CONFIG_FATFS_ALLOC_PREFER_EXTRAM=n`、`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`、`CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384` |
| DMA 红线 | `s_write_text`/`s_read_buf`（TF 卡）、`s_raw`（I2S）、`s_ap_raw`（WiFi 扫描原始结果）、LCD/SDMMC 缓冲 |
| 逻辑红线 | UTF-8 字符边界截断、`app_bus_post_llm` 先于 `CHAT_MSG_AI_END` 的顺序（README 第七节）、打字机收尾的静态→动态文本转换 |
| 流程红线 | `sdkconfig` 与 `sdkconfig.defaults` 两份同步，改完必须重新 build + flash |
| 主要未决风险 | ① P1-7 在 Flash 写期间 PSRAM 栈的稳定性；② P1-8 批次 B 对 640 KB 上传吞吐的影响；③ P0-4 静态文本生命周期（已给防御代码，仍需实机连续两轮验证） |
| 版本差异 | 本工程构建用 IDF 5.5.5；当前 shell 的 `$IDF_PATH` 是 5.1.4。`xTaskCreatePinnedToCoreWithCaps` 两版都有，但交接与编译请以 5.5.5 环境为准 |

**实机基线参考**：`log.txt`（2026-10-27 构建，与当前 11-01 固件可能非同一版本）记录 `内部堆空闲 64787 B / DMA 堆 57087 B / 总空闲 6319991 B`，仅作量级参照；改动前后请以同一固件版本自测为准。

---

*本文档为改动交接说明，不含任何已落地的代码变更；工作区文件保持原样。*
