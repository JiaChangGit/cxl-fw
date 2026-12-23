# CXL Memory Tiering Lab

A computer can have fast memory that is close and extra memory that is farther away.
This lab builds such a machine in QEMU, with an emulated CXL memory device, and lets a real Linux kernel move pages between the two.
It counts which pages are used often, keeps those in the fast part, and checks every move by asking the kernel where the page really is.
This README explains the idea for newcomers in Traditional Chinese; the [key-points report](docs/key-points.md) is the short technical version.

---

記憶體不夠時，可以多接一塊比較遠的記憶體，CXL 就是這種接法的標準。問題是：**哪些資料該放近的，哪些可以放遠的？** 這個專案用 QEMU（以軟體模擬一台電腦的工具）做出一台有兩種記憶體的機器，在裡面的 Linux 上真的搬資料，再查清楚有沒有搬對。不需要 CXL 的硬體。

想直接看設計決定和量到的數字，讀[重點報告](docs/key-points.md)。

## 先想像書桌和儲藏室

書桌伸手就拿得到，但只放得下幾本書。儲藏室很大，每次去都要走一段路。聰明的做法是記下最近常翻哪幾本，把它們留在桌上，很久沒碰的收回儲藏室。

```mermaid
flowchart TB
    A["① 程式讀寫資料<br/>同時數每一頁被用了幾次"] --> B["② 分出常用和不常用的頁"]
    B --> C["③ 先把不常用的頁<br/>從近的搬到遠的，空出位置"]
    C --> D["④ 再把常用的頁<br/>從遠的搬到近的"]
    D --> E["⑤ 問核心：每一頁現在到底在哪裡？"]
    E -->|下一輪| A
```

1. 記憶體以「頁」為單位管理，一頁 4 KiB。程式每一輪讀 25,000 次，並數每頁被讀幾次。
2. 只看一輪容易誤判，所以把最近幾輪的次數合起來看，常用的才算「熱」。
3. 近的記憶體有上限，要先搬走不常用的頁。
4. 再把熱的頁搬進來。
5. 搬移的要求可能只成功一部分，所以每次都重新問核心（Linux 裡管理記憶體的部分），不拿「我要求過」當成「已經搬好」。

跑到一半時，程式會突然改用另一批資料。這時才看得出方法好不好：原本搬好的位置全部過時，它要自己發現並重新安排。

## 自己跑一次

需要 Ubuntu 26.04（WSL2 也可以）。分成輕的和重的兩段，建議先做輕的。

**輕的：只測搬移的判斷，不開虛擬機。** 先下載，再安裝[套件清單](configs/host-packages.txt)裡的套件：

```bash
git clone https://github.com/JiaChangGit/cxl-fw.git
cd cxl-fw
sudo apt-get update
sudo apt-get install -y --no-install-recommends $(cat configs/host-packages.txt)
```

裝好之後執行：

```bash
make check-quick
make tierlab-test
```

第一個檢查設定和 Python 測試，最後應該印出 `Quality gate: PASS (quick)`；第二個編譯搬移程式並跑四項測試，應該是 `100% tests passed`。在作者的電腦上兩個加起來約 20 秒。這一段用假的核心回應來測試，沒有真的搬任何頁。

**重的：建出整台機器，在裡面真的搬。** 要編譯 QEMU 和 Linux，至少留 35 GiB 磁碟空間，電腦要支援 KVM（讓虛擬機跑得快的功能）：

```bash
make doctor
make build BUILD_JOBS=2
make migrate-test
make policy-test
```

`make doctor` 先看電腦夠不夠條件，出現 `Host environment: READY` 才往下；缺套件時先跑一次 `make setup-host`。`make build` 在作者的電腦上，編譯 QEMU 約 5 分鐘、Linux 約 10 分鐘，最後做虛擬機的磁碟映像時會問你的密碼。`make migrate-test` 把 16,384 頁搬過去再搬回來；`make policy-test` 比較三種做法。每一步會產生什麼、失敗先看哪裡，寫在[教學第 2 章](docs/cxl-mm-tutorial.md#build)。

## 最容易弄錯的三件事

**裝置看得到，不等於記憶體能用。** Linux 發現 CXL 裝置之後，還要建立一段位址範圍、交給記憶體管理、再把它上線，程式才拿得到。

**搬完之後，程式裡的位址沒有變。** 程式看到的是虛擬位址，核心在背後換掉它對應的實體頁。所以「指標還能用」不能證明搬過，要去問核心這一頁在哪個節點。

**頁都搬走了，也還不能拔掉記憶體。** 自己的程式搬空了，那塊記憶體裡可能還有別人的頁。要等核心同意把整塊下線，才算真的空出來。只要有一頁正被別人拿著，核心就會一直等：[程式還在用，就把記憶體撤走](docs/live-offline.md)。

## 名詞

| 名詞 | 白話 |
|---|---|
| CXL | 一種連接處理器和裝置的標準，可以用來加裝記憶體 |
| 頁（page） | 記憶體管理的最小單位，這裡是 4 KiB |
| NUMA 節點 | 一組記憶體的編號；不同節點離處理器的遠近可能不同 |
| `move_pages` | 請 Linux 搬移頁、或查詢頁在哪個節點的系統呼叫 |
| 熱（hot）、冷（cold） | 最近常用、最近少用 |
| Host、Guest | 你的電腦、QEMU 裡面那台電腦 |
| 下線（offline） | 核心不再使用某一塊記憶體 |

更完整的列表在[教學的名詞速查](docs/cxl-mm-tutorial.md#131-名詞速查)。

## 接著讀什麼

1. [從建置到核心追蹤](docs/cxl-mm-tutorial.md)：完整教學，從兩種記憶體的差別，一路追到 Linux 核心怎麼搬一頁。會用 C/C++ 和 Linux 命令列就能讀。也有[離線 HTML](docs/cxl-mm-tutorial.html)，下載後用瀏覽器開啟。
2. [程式還在用，就把記憶體撤走](docs/live-offline.md)：一篇短的，看撤到一半卡住時怎麼收拾。
3. [重點報告](docs/key-points.md)：設計決定、量到的數字、沒有驗證什麼。
4. [實作規格](cxl_memory_tiering_codex_implementation_v2.html)：完整的範圍和驗收條件。

以下是要動手改程式、或要查驗證紀錄時才需要的資料。

## 全部的命令

在 WSL 的專案根目錄執行（以下假設 checkout 位於 `~/src/cxl-fw`，請依實際位置調整）：

~~~bash
make doctor       # 工具、套件、資源與 KVM API/空 VM 檢查
make check-quick  # 規格/來源、設定與 Python 單元測試
make check        # Host、C++/sanitizer、三次 boot、M1–M5 Guest 驗證
make boot-test    # 單獨重跑 G0（每次使用新的 qcow2 overlay）
make migrate-test # 建 tierlab，單獨重跑 M1／G1-G2
make policy-test  # native core/FakeMigrator 測試，再跑 M2／G3
make offline-test # drain、逐 block offline 與 teardown，跑 M3／G4
make trace-test   # upstream migration baseline、syscall/trace/query，跑 M4／G5
make live-offline-test # 程式一邊工作一邊撤走記憶體，跑 M5／G6
make demo         # 重算已保存的 G0–G5 證據，不建置、不啟 VM
make tierlab-test # Host 假 syscall/core 契約測試，不操作 Host 頁面位置
~~~

從 Windows PowerShell 可以直接執行：

~~~powershell
wsl.exe -d Ubuntu-26.04
~~~

進入 WSL 後，執行 `cd ~/src/cxl-fw` 和 `make check`。

Host 條件報告存於 results/host/environment.json；完整檢查報告位於 .paef/reports/latest-full.json；Guest gates 位於 results/gates/。各 run 保存命令、input hashes、console、QMP、dmesg；M1 另存 CXL/DAX/sysfs、逐頁原始移頁紀錄與 Host 重算的 migration_verified.json。M2 的 shared/policy.jsonl 保存完整 counts、before/window_end/after、逐批 rc/errno/status、掃描與干擾計數器，policy_verified.json 保存 Host 重算的逐輪 HFR/AWFR、cold-start 與穩態指標。每個 M2 run 原始紀錄約 144 MiB，Host 串流驗證。M3 另存 shared/drain.jsonl、offline.jsonl 與 CLI 證據，offline 失敗時保存逐 block 快照，由 offline_verified.json 重算 G4。M4 保存 trace_batches.jsonl、trace.log、trace_formats/、collector.json、兩份 TAP 與 upstream baseline build provenance；trace_verified.json 逐批核對 markers、實際 migration events、query 與 loss counters。這些都是本機產物，不提交 Git。make doctor 不啟 Guest；make boot-test、make migrate-test、make policy-test、make offline-test、make trace-test、make live-offline-test、make check 會啟動指定 QEMU。

若要在另一台相同 Ubuntu 26.04 重建 Host：

~~~bash
make setup-host
make build BUILD_JOBS=2
make check
~~~

setup-host 僅安裝 [套件清單](configs/host-packages.txt) 中欠缺的項目，將目前使用者加入 kvm 群組。它不 upgrade 系統、不改 .wslconfig／裝置 mode，也不建置 QEMU 或 Guest。群組變更後需使用新登入程序；若原 session 還沒取得群組，先重新登入再檢查。

系統套件的版本以當時 Ubuntu repository 為準，doctor 保存實際版本；這不是可重建同一 Host image 的鎖檔。Host qemu-img 管理 overlay，Guest 一律由自編的釘版 QEMU 11.1.0 啟動。

## 建置與來源

~~~bash
make build BUILD_JOBS=2  # 依序 QEMU、kernel、tierlab、上游 MM selftest、rootfs；rootfs 階段需 sudo
~~~

版本與來源雜湊固定於 configs/versions.lock.json。QEMU 初始來源以官方 release manager 的 detached signature 驗證；Linux 以官方 HTTPS checksum 表核對。後續 scripts/build.py 下載與重跑都核對鎖定 SHA256，不自動升版。來源驗證資料存 downloads/ 與 build/qemu-source-signature.log。

所有重型 build／VM 使用 build/heavy.lock；不與其他 VM/build 同時執行。成功 rootfs 可重用；輸入改變或失敗產物需依 builder 訊息檢查，不會無條件遞迴刪除目錄。新機完整重建需先 make setup-host；rootfs 的套件版本與映像 hash 另外記於 images/rootfs.packages.tsv／rootfs.meta.json，不宣稱套件鏡像未來仍可重建相同 image。

本專案核心僅供 QEMU 測試：啟用上游 CONFIG_CXL_REGION_INVALIDATION_TEST，允許 Hypervisor 下的 region 配置；6.18.56 的 x86 路徑原本會拒絕此 cache invalidation。這不驗證實體硬體 cache 一致性，也不作為實體 CXL 部署設定。CONFIG_ZONE_DEVICE=y 另外提供 devdax 所需的 page map；只啟用 DEV_DAX 不足以完成模式切換。DRAM 以明確 NUMA backend 產生 SRAT；CXL 節點、位址與 block 範圍由 Guest 讀取。所有 CXL/sysfs 與真實 move_pages 操作僅發生在指定 Guest。

## 驗證紀錄

下列 PASS 是 2026-11-06 在一台電腦上完成的結果。映像、原始紀錄與本機報告不包含在 Git 儲存庫中；新環境需依建置步驟重新執行，才能產生自己的證據。`make demo` 需要先有與目前輸入相符的完整 G0–G5 本機結果。

<details>
<summary>各階段的詳細結果</summary>

- 檢查：`make check-quick` 與 `make check` 由 `.paef/scripts/quality_gate.py` 依 `.paef/quality.json` 執行，任何必要檢查失敗就整體失敗。
- Host：Ubuntu 26.04／WSL、C/C++ 工具鏈、除錯與 QEMU 建置相依、KVM 權限。
- **M0／G0 PASS**：QEMU 11.1.0 與 Linux 6.18.56 自編、Ubuntu resolute rootfs、標準 systemd init；KVM 連續三次乾淨 boot/shutdown，三個不同 boot ID。
- **M1／G1-G2 PASS**：1 GiB volatile CXL → RAM region → DAX/kmem；8 個 128 MiB blocks 全部 online Movable。動態辨識 DRAM node 0 與 CXL node 1，沒有固定 slow nid。
- C++17 tierlab 對 64 MiB／16384 個 4 KiB 匿名頁執行 query/move/query；雙向各 16384/16384 成功，CXL 上重寫後返回 DRAM，完整性錯誤與缺值皆為 0。非法節點、非法位址及解除映射位址的真實負例皆通過。
- **M2／G3 PASS**：128 MiB／32768 頁、每輪 25000 ops，B0/B1/B2 各跑 seeds 1、7、42 與 60 epochs，共 540 輪。三 seeds 的 B2 最後 10 輪 ready HFR 中位數皆為 1.0，於 epoch 37（切換後第 8 輪）達到 ≥0.80；原訂門檻未調降。
- PolicyCore 只接 counts 與實際位置，含 EWMA／hysteresis、兩方向共用 attempts budget、實際 fast cap、cooldown 與 EBUSY backoff。Host 獨立重播 trace，以原始 kernel query 重算指標；完整性、query、cap 與 budget 全通過。
- B2 最後 10 輪 AWFR 約 89.96–90.10%；B1 約 2.29–2.33%，B0 為 0。這是 placement 結果，沒有宣稱實體 CXL speedup。
- **M3／G4 PASS**：128 MiB／32768 頁從 CXL 全移回 DRAM，query 與完整性錯誤皆為 0；解除 mapping 後，8 個白名單 blocks 全部 offline，再完成 devdax → disable-region → destroy-region，核對 region／DAX 已移除。
- Drain 讀取當下 DRAM node free／MemAvailable，保留 256 MiB 餘裕；每批最多 256 頁、每頁最多 3 次、Guest deadline 60 秒。Host 的 300 秒 VM timeout 處理 kernel syscall 卡住的情況，不並行重試。容量不足、partial rollback、rollback 再失敗與不可讀狀態由 FakeMigrator／MockSysfs 測試驗證，沒有冒稱真實 Guest 故障注入。
- **M4／G5 PASS**：隔離 trace instance／單一 reader、PID filter、monotonic markers、5 個 migration TAP cases、上游 MM migration baseline 與 Host 獨立 trace 對照。4 次 migration events 的成功數為 64、64、32、32；非法 target 的 trace 為空且 query 不變，全部 CPU 的 trace loss 為 0。
- 從實際 trace 衍生的缺事件、錯 batch 與截斷三個反例皆遭拒絕，明確標為 modeled；另有 29 個 validator 合成證據測試與 7 個 collector 測試，不冒稱真實 kernel 故障注入。
- **完整 make check PASS**：11 項 checks、G0–G5 真實 KVM Guest、4 項 C++ contracts 與 4 項 ASan／UBSan；最後補強後的 make check-quick 共 171 項 Python 測試 PASS。
- **M5／G6 PASS（2026-12-23）**：程式持續讀寫 128 MiB 時撤走 1 GiB CXL。一頁由 pipe 持有時，最後一個 block 的 offline 等 10 秒不返回，送訊號後得到 EINTR 且 block 回到 online；其餘七個 block 倒序恢復。釋放該頁後八個 block 全部 offline，並完成 region／DAX 移除。全程內容錯誤為 0；核心 tracepoint 記錄兩次 offline 各以 `reason=memory_hotplug` 搬移 32,769 頁。由 `scripts/validate_live_offline.py` 從原始事件、topology 與 dmesg 重算。
- Host doctor 仍只檢查 Host 條件；實際 Guest 結果以 results/gates/G0.json、M1.json、M2.json、M3.json、M4.json 與各 run 原始紀錄為準。

</details>

第一版 M0–M4／G0–G5 已完成。最後完整驗證為 2026-11-06（台灣時間），報告見 .paef/reports/latest-full.json，最後 Python／規格檢查見 latest-quick.json，展示重算見 results/demo.json。規格裡另外列了兩個獨立實驗：R2（一邊工作一邊撤走記憶體）在 2026-12-23 完成，就是 M5／G6，見[這一章](docs/live-offline.md)。規格原本讓寫入的程式在撤走時暫停，實際做的是不暫停；R1（DAMON observer）沒有做。`make demo` 只重算 G0–G5。M1–M4 的 Host evaluator 從 kernel query 與原始證據重算結果，不使用 policy 的狀態作評分。

五分鐘展示：執行 make demo，依序看拓樸、單批 syscall／trace／query、B0/B1/B2 phase shift 指標、invalid target 與 offline guard，再開輸出指向的原始證據。demo 會重算已保存的實際 Guest 結果，拒絕與目前 binary/image 不同的舊結果，不啟動 VM 或編譯。追查完整的 trace 重新執行 make trace-test。

## 從 PAEF 採用什麼

| 採納 | 用途 |
|---|---|
| quality_gate.py | 用明確 argv 執行必要檢查，失敗不能被 local override 覆蓋 |

只採用這一支腳本，原始檔未修改，來源、版本、ZIP SHA256 與檔案 hashes 見 [.paef/upstream.json](.paef/upstream.json)，授權見 [.paef/LICENSE](.paef/LICENSE)。

未安裝 PAEF 附的 manager、MCP server、hooks、CI 或通用 profiles；`.github/workflows/check.yml` 是本專案自己寫的。使用專案自有的 cxl-m4 profile，保留 Host checks，加入實際 CMake/CTest、ASan/UBSan 與 Guest gates。後續升級需先比對採納檔，不直接對此 checkout 執行 manager update。

## 安全與公開範圍

`make setup-host` 與 rootfs 建置使用 sudo；執行前請檢視腳本與來源。Guest 的 9p 共用目錄可寫，並以執行 QEMU 的 Host 使用者權限存取；只提供可信任的 Guest 程式與本次 run 必需的檔案，不要放入私鑰、憑證或其他私人資料。Guest 身分檢查是避免誤操作的保護，並非用來隔離不可信程式的安全邊界。

`.gitignore` 排除本機映像、紀錄、建置產物與常見憑證檔案，但不能偵測所有敏感資料。分享紀錄或手動使用 `git add -f` 前，仍需自行檢查內容。採用的 PAEF 檔案保留 [.paef/LICENSE](.paef/LICENSE)，離線圖表使用的 Mermaid 11.12.1 授權見 [docs/MERMAID-LICENSE.txt](docs/MERMAID-LICENSE.txt)。

## 授權

本專案自己寫的檔案採用 [MIT](LICENSE)；上面兩項保留它們原本的授權。
