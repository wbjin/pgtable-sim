---
theme: default
title: The Problem With Page Tables
colorSchema: light
aspectRatio: 16/9
transition: fade
---

<div class="cover">
  <h1>The Problem With<br>Page Tables</h1>
  <p>A deep dive into IOMMU address translation</p>
  <p class="author">Wonbin Jin</p>
</div>

---
class: agenda-slide
---

# Content

- IOMMU background (5 minutes)
- Page table reclaim (15 minutes)
- pgtable-sim (15 minutes)
- Final thoughts (5 minutes)

---

<div class="section-slide">
  <h1>IOMMU background</h1>
</div>

---

# The IOMMU protects memory from DMA writes

<div class="iommu-flow">
  <div class="flow-box">Device<span>DMA write to an IOVA</span></div>
  <div class="flow-arrow">→</div>
  <div class="flow-box flow-focus">IOMMU<span>Translate + check mapping</span></div>
  <div class="flow-arrow">→</div>
  <div class="flow-box">Memory<span>read/write</span></div>
</div>

<!-- A device issues DMA using an I/O virtual address. The IOMMU translates it through a domain's page tables and only permits access to mapped physical memory. -->

---
class: mapping-slide
---

# Multilevel page tables

<div class="mapping-explainer">
  <img src="/assets/leaf-mapping.png" alt="Three-level page table: an L0 table points to a newly allocated L1 table, then to a newly allocated L2 table with a 4 KiB leaf mapping" />
  <div class="mapping-steps">
    <p><strong>3–4 levels</strong></p>
    <p><strong>Map:</strong> allocate child tables along the path</p>
    <p><strong>Unmap:</strong> this 4 KiB path does not reclaim them</p>
  </div>
</div>

<div class="mapping-example"><code>iommu_map(domain, 0, paddr, 4096, prot, gfp);<br>iommu_unmap(domain, 0, 4096);</code><span>Leaf removed. Child tables remain.</span></div>

<!-- This is the three-level sketch from the write-up. L0 already exists; the map allocates L1 and L2, then installs a 4 KiB leaf. This particular small unmap leaves the child tables allocated and L2 empty. A sufficiently aligned whole-child unmap can reclaim tables, so the statement is specific to this path. The calls are illustrative Linux IOMMU API syntax. -->

---
class: pgtable-free-slide
---

# A full 2 MiB unmap can free the child table

<img class="pgtable-free-image" src="/assets/pgtable_freeing.png" alt="Mapping 512 4 KiB leaves allocates an L2 table; unmapping the whole 2 MiB range frees that L2 table while L1 remains" />

<!-- The user's diagram contrasts a set of 512 4 KiB leaves with one full 2 MiB unmap. This full child-range unmap can reclaim the L2 table. It does not imply that every 4 KiB unmap frees a table; the preceding slide shows the small-unmap path leaving empty child tables. Level labels follow the supplied three-level diagram. -->

---

<div class="section-slide">
  <h1>Page table reclaim</h1>
</div>

---

# Problem

<div class="problem-stats">
  <div><strong>8 MiB</strong><span>average empty page tables on Pixel devices</span></div>
  <div><strong>40+ MiB</strong><span>on some devices</span></div>
</div>

<p class="problem-note">Memory savings were a key target, especially with DDR shortages.</p>

<!-- The Pixel figures and team priority come from the presentation notes supplied by Wonbin. These numbers are not established in the public write-up. -->

---
class: challenge-slide
---

# Challenges

<div class="plain-rows">
  <p>Track empty tables efficiently</p>
  <p>Choose when to free: unmap, async, or memory pressure?</p>
</div>


<!-- The write-up describes the race: removing a pointer from the parent does not protect a thread that already followed it. The pKVM serialized-lock detail comes from Wonbin's presentation notes. Walk-cache invalidation and unmap latency are related concerns to mention orally if useful. -->

---
class: tracking-slide
---

# Tracking empty tables

<div class="tracking-layout">
  <div class="tracking-options">
    <div class="tracking-option"><b class="tracking-mark">×</b><div><strong>Full scan</strong><span>512 checks per table × up to 512³ terminal tables</span></div></div>
    <div class="tracking-option"><b class="tracking-mark">×</b><div><strong>Pointer index</strong><span>More state, memory, and pointer bookkeeping</span></div></div>
    <div class="tracking-option chosen"><b class="tracking-mark">✓</b><div><strong>Unused descriptor bits</strong><span>Store child valid-entry count in parent; no scan</span></div></div>
  </div>
  <div class="tracking-diagram">
    <div class="tracking-label">ARM VMSAv8 parent descriptor</div>
    <div class="tracking-parent"><span>next-level table address</span><strong>valid_count = 3</strong></div>
    <div class="tracking-arrow">↓</div>
    <div class="tracking-label">Child page table</div>
    <div class="tracking-child"><span>valid</span><span>valid</span><span>valid</span><span>···</span><span>empty</span></div>
  </div>
</div>

<!-- The parent descriptor's count tracks valid child entries. The example starts at three. Unmap decrements the count; zero means the child table can be reclaimed, subject to the safety constraints discussed earlier. The full-scan bound assumes 4 KiB pages, 512 entries per table, and a fully populated four-level address space. A separate index was rejected because it would need extra allocation and pointer lifecycle bookkeeping. -->

---
class: free-timing-slide
---

# When to free?

<div class="reclaim-options">
  <div><strong>Free on unmap</strong><span>Reclaim immediately after a mapping ends.</span></div>
  <div><strong>Periodic worker</strong><span>Scan at a fixed interval.</span></div>
  <div class="chosen"><strong>Memory pressure</strong><span>Reclaim when empty tables actually matter.</span></div>
</div>

<!-- Prior rationale: modem and Wi-Fi clients depend on existing map/unmap latency; changing their mapping strategy was not practical. Freeing intermediate page tables requires a page-walk-cache flush before reuse, adding latency to unmap. An async worker avoids that path but needs a trigger. Empty tables matter most under memory pressure, so use kernel reclaim. A shrinker may run in direct reclaim or background reclaim; it is not necessarily asynchronous. -->

---
class: reclaim-tradeoffs-slide
---

# Why not unmap or periodic scans?

<div class="reclaim-tradeoffs">
  <div>
    <span class="tradeoff-label">Hyrum's law</span>
    <h2>Free on unmap</h2>
    <p>Clients such as modem and Wi-Fi depend on existing unmap latency.</p>
    <p>Freeing a table requires a walk-cache flush before reuse, slowing that hot path.</p>
  </div>
  <div>
    <span class="tradeoff-label">Unnecessary work</span>
    <h2>Scan periodically</h2>
    <p>Unecessary work when there is no memory pressure.</p>
  </div>
</div>

<!-- Hyrum's law here means clients can come to rely on existing unmap performance even if that latency is not an explicit API guarantee. The user's account names modem and Wi-Fi clients and says their mapping strategies could not practically be changed. A page-walk cache stores intermediate translation results. A table must not be reused until stale walk-cache references are invalidated, adding cost to unmap. Periodic reclaim would pay for scans regardless of whether memory is scarce. -->

---
class: shrinker-slide
---

# Kernel shrinker

<p class="shrinker-intro">A hook that lets the kernel ask a subsystem to release memory under pressure.</p>

<div class="shrinker-columns">
  <div>
    <h2>Register once</h2>
    <pre><code>s = shrinker_alloc(flags, "name");
s-&gt;count_objects = count_fn;
s-&gt;scan_objects  = scan_fn;
shrinker_register(s);</code></pre>
  </div>
  <div>
    <h2>Two callbacks</h2>
    <p><code>count_objects()</code><span>How many objects could be freed?</span></p>
    <p><code>scan_objects(sc)</code><span>Try to free a requested number.</span></p>
  </div>
</div>

<p class="shrinker-trigger">Memory pressure → direct reclaim or kswapd → count, then scan</p>

<!-- The registration sketch is illustrative current-mainline API, not code from the user's pKVM tree. Linux include/linux/shrinker.h defines count_objects, scan_objects, shrinker_alloc, and shrinker_register. count_objects reports freeable objects; scan_objects attempts to reclaim them using shrink_control, including nr_to_scan. The VM invokes shrinkers during reclaim, which may run in an allocating task or background kswapd. Sources: https://github.com/torvalds/linux/blob/master/include/linux/shrinker.h ; https://github.com/torvalds/linux/blob/master/mm/shrinker.c ; https://docs.kernel.org/core-api/mm-api.html -->

---
class: shrinker-path-slide
---

# From memory pressure to page tables

<div class="shrinker-path">
  <div>Memory pressure</div><span>↓</span>
  <div>Host kernel memory reclaim</div><span>↓</span>
  <div>IOMMU shrinker callback</div><span>↓</span>
  <div>HVC into pKVM (EL2)</div><span>↓</span>
  <div class="path-result">Walk eligible domains → <code>valid_count == 0</code> → free table</div>
</div>

<!-- Proposed architecture. The host kernel invokes the IOMMU shrinker during reclaim. The callback enters pKVM through an HVC; pKVM walks eligible domains and reclaims empty tables using the descriptor count. The actual reclaim path must preserve page-table synchronization and invalidate relevant walk-cache entries before memory is reused. -->

---
class: shrinker-design-slide
---

# How much work should each scan do?

<div class="design-columns">
  <div>
    <h2>Choose a domain</h2>
    <p><strong>Round robin</strong><span>Share reclaim work across domains.</span></p>
    <p><strong>Greedy</strong><span>Start where empty tables are most likely.</span></p>
  </div>
  <div>
    <h2>Make walks cheaper</h2>
    <p><strong>Cache intermediate walks</strong><span>Reuse traversal state within a scan.</span></p>
    <p><strong>Bound each scan</strong><span>Keep a cursor and resume next time.</span></p>
  </div>
</div>

<!-- These are design choices considered for a proposed shrinker, not implemented optimizations. A greedy policy would need a useful estimate of reclaimable tables, and cached walk state needs invalidation when mappings change. A scan budget and cursor could keep one callback from doing unbounded work. -->

---
class: shrinker-rejected-slide
---

# Shrinker design rejected

<div class="rejection-reason">
  <p>It added complexity to an already complex system.</p>
  <p>The memory savings did not justify the stability risk.</p>
</div>

<!-- The proposed reclaim path crossed host-kernel and pKVM boundaries and added scanning, synchronization, and invalidation work. The design was rejected; this is the user's account of the decision, not a claim that the patch was merged. -->

---
class: single-page-slide
---

# So did I waste my time?

<p class="mapping-discovery">No. <code>iommu-single-page-size</code> forced 4 KiB mappings for some clients.</p>

<img class="mapping-comparison-image" src="/assets/4KiBvs2MiB.png" alt="4 KiB mappings use 512 leaf entries and an additional table; a 2 MiB block uses one entry" />

<p class="mapping-overhead">2 GiB ÷ 2 MiB = 1,024 extra tables × 4 KiB = <strong>4 MiB overhead</strong></p>

<!-- While designing and preparing the reclaim patch, the user noticed higher page-table overhead for some clients and traced it to the iommu-single-page-size device-tree property. For an aligned, contiguous 2 MiB physical range and aligned IOVA, one block entry can map the range; forcing 4 KiB mappings requires 512 leaf entries and an additional page table. The supplied diagram uses L0–L2 labels; level numbers depend on the translation configuration. Across an aligned 2 GiB range, 1,024 separate 2 MiB regions each require a 4 KiB leaf table when mapped with 4 KiB pages, for 4 MiB additional table memory. This excludes shared upper-level tables and assumes the block-mapping alternative is possible. This finding came from the user's account and is not yet in the blog draft. -->
---
class: targeted-fix-slide
---

# Targeted fix

<div class="unmap-equivalence">
  <code>unmap(size=2 MiB, pgcount=1)</code>
  <b>=</b>
  <code>unmap(size=4 KiB, pgcount=512)</code>
</div>

<p class="unmap-span">Both cover the same aligned 2 MiB range.</p>

<div class="targeted-diff-label">io-pgtable-arm.c · <code>__arm_lpae_unmap()</code></div>

<div class="targeted-diff">
  <div class="removed">- if (size == ARM_LPAE_BLOCK_SIZE(lvl, data)) {</div>
  <div class="added">+ if (size == ARM_LPAE_BLOCK_SIZE(lvl, data) || size * pgcount == ARM_LPAE_BLOCK_SIZE(lvl, data)) {</div>
</div>

<p class="targeted-benefit">Makes it faster! Fewer leaf operations and one large TLB invalidation</p>

<!-- The two forms describe the same address span, not identical page-table contents. In current mainline __arm_lpae_unmap, the size==ARM_LPAE_BLOCK_SIZE check selects the current level, then pgcount sets num_entries; later code uses size for return bytes and io_pgtable_tlb_add_page. Replacing only the condition is insufficient and could be incorrect, including when size * pgcount overflows. A complete implementation must recognize a full aligned child table, clear/free it safely, preserve return-byte accounting, and use valid walk-cache/TLB invalidation. The user reports a faster 2 MiB-range unmap path because it does less entry work and can issue one large invalidation rather than many small ones; actual behavior can depend on the IOTLB gather and hardware. Source: https://github.com/torvalds/linux/blob/master/drivers/iommu/io-pgtable-arm.c -->

---

<div class="section-slide">
  <h1>pgtable-sim</h1>
</div>

---

<div class="tool-slide">
  <h1>pgtable-sim</h1>
  <div class="simple-lines">
    <p>Simulates IOMMU and DMA map/unmap calls.</p>
    <p>Tracks IOVAs, physical pages, and page tables.</p>
    <p>Exports traces, plots, and animations.</p>
  </div>
  <p class="tool-purpose">I use it to see how mapping choices affect table memory.</p>
</div>

<!-- pgtable-sim contains a C++ simulator for IOMMU and DMA APIs, buddy and IOVA allocators, plus Python analysis tools. It records page-table state and memory statistics. -->

---
class: code-slide
---

# The interface mirrors map and unmap

<p class="code-label">C++ · iommu_api.hpp</p>

```cpp
MAP_RESULT map(int domain, vaddr_t iova,
               paddr_t paddr, size_t size);

size_t unmap(int domain, vaddr_t iova,
             size_t size);
```

<p class="code-takeaway">Run experiments on different allocation workloads and analyze</p>

<!-- Selected methods from code/iommu_api.hpp. IOVA, physical address, and size are the inputs varied in the experiments. -->

---
class: code-slide
---

# Example simulation

```cpp
IOMMU iommu(page_size, 4, trace);
int domain = iommu.domain_alloc().value();

for (vaddr_t iova = 0; iova < limit; iova += stride) {
  iommu.map(domain, iova, backing, page_bytes);
  iommu.record_stats(domain);
  iommu.unmap(domain, iova, page_bytes);
  iommu.record_stats(domain);
}
```

<!-- The actual workload checks every return value and records a trace. This excerpt preserves its map/measure/unmap/measure loop. -->

---

# How bad can it get?

<p class="scenario-rule">Map 4 KiB → unmap → advance 2 MiB → repeat</p>

<div class="stride-diagram">
  <div class="stride-region"><span>0</span><i></i><b>empty L3 table</b></div>
  <div class="stride-region"><span>2 MiB</span><i></i><b>empty L3 table</b></div>
  <div class="stride-region"><span>4 MiB</span><i></i><b>empty L3 table</b></div>
  <div class="stride-more">···</div>
</div>

<p class="stride-conclusion">Each 4 KiB probe reaches a new table. Unmapping leaves it empty.</p>

<!-- This is a contrived worst-case sweep, not a typical driver workload. Successive addresses are 0x00000000, 0x00200000, 0x00400000, and so on. -->

---
class: animation-slide
---

# Empty tables accumulate

<img class="trace-animation" src="/assets/iommu_iova_sweep_small.gif" alt="Animated IOVA sweep showing retained empty page tables" />

<!-- Let the animation play while explaining that each short-lived mapping can leave an empty child table. -->

---

# After the 512 GiB sweep

<div class="three-stats">
  <div><strong>262,144</strong><span>map calls</span></div>
  <div><strong>1 GiB</strong><span>empty tables</span></div>
  <div><strong>0 B</strong><span>mapped memory</span></div>
</div>

<p class="iova-scale">Each 2 MiB of IOVA span leaves one 4 KiB empty table. <strong>Table memory grows linearly with IOVA span.</strong></p>

<!-- The 512 GiB IOVA sweep used 4 KiB mappings spaced 2 MiB apart. At the final report it had 262,144 empty tables, about 1 GiB of empty-table memory, and no mapped pages. The simulator screenshot also reports 262,144 unmap calls. -->

---

<div class="section-slide">
  <h1>Experiment 1,<br>mapping sizes</h1>
</div>

<!-- Section divider for the mapping-size experiment. -->

---
class: experiment-setup-slide
---

# Mapping size sweep

<div class="experiment-setup">
  <section>
    <h2>Fixed</h2>
    <ul>
      <li>64 MiB mapped</li>
      <li>IOVAs: top-down, 4 KiB aligned</li>
      <li>Physical backing: contiguous, 4 MiB aligned</li>
    </ul>
  </section>
  <section>
    <h2>Varied</h2>
    <ul><li>Map-call size: 4 KiB → 4 MiB, in 4 KiB steps</li></ul>
  </section>
</div>

<!-- The size_comparison simulation maps a fixed 64 MiB payload. Its IOVA allocator uses top-down, page-aligned (4 KiB) placement; a given call's IOVA is not guaranteed to align to 2 MiB. Physical backing is contiguous and comes from clean order-10 allocations, each 4 MiB aligned. The sweep varies the maximum map-call size from 4 KiB to 4 MiB in 4 KiB steps, with a shorter final call as needed. -->

---
class: plot-slide zoom-slide
---

# Bigger calls need fewer map calls

<div class="panel-zoom panel-tl" role="img" aria-label="Zoomed plot of successful IOMMU API calls falling as map-call size increases"><img src="/assets/size_sweep_comparison.png" alt="" /></div>
<p class="zoom-axis">Map-call size (MiB): 0 → 4</p>
<p class="plot-explainer">Calls fall roughly as 64 MiB ÷ map-call size.</p>

<!-- 64 MiB total mapped in every workload. The number of calls is roughly 64 MiB divided by the configured maximum call size, rounded up. -->

---
class: plot-slide zoom-slide
---

# Table memory drops at aligned 2 MiB calls

<div class="panel-zoom panel-tr" role="img" aria-label="Zoomed plot of peak and final page-table memory across map-call sizes"><img src="/assets/size_sweep_comparison.png" alt="" /></div>
<p class="zoom-axis">Map-call size (MiB): 0 → 4</p>
<p class="plot-explainer">Blue is peak during mapping. Orange is retained after unmap = final tables × 4 KiB.</p>

<!-- Peak table memory stays near 140 KiB for most sizes. At exactly 2 MiB and 4 MiB the simulator can use aligned block mappings and avoid L3 tables. The final-retained line falls between those points because larger unmaps free more entire tables. -->

---
class: plot-slide zoom-slide
---

# More tables are freed by larger unmaps

<div class="panel-zoom panel-bl" role="img" aria-label="Zoomed plot of page tables retained after unmapping"><img src="/assets/size_sweep_comparison.png" alt="" /></div>
<p class="plot-explainer">Final table count tracks the orange memory line: larger unmaps free more L3 tables.</p>

<!-- Between 2 MiB and 4 MiB, more unmap calls span complete 2 MiB table ranges and free L3 tables. The sharp dips occur when call boundaries repeatedly align with those ranges. These are different from the exact 2 MiB and 4 MiB points, which avoid L3 allocation. -->

---
class: coverage-slide
---

# Why larger unmaps can free more tables

<p class="coverage-intro">An L3 table covers 2 MiB of IOVA. One unmap must cover that whole range to free it.</p>

<div class="coverage-axis"><span>0</span><span>2</span><span>4</span><span>6</span><span>8</span><span>10 MiB</span></div>

<div class="coverage-case">
  <div class="coverage-head"><strong>2.25 MiB calls</strong><span>1 of 5 tables freed</span></div>
  <div class="coverage-row"><b>L3 tables</b><div class="coverage-tables"><span>0–2</span><span>2–4</span><span>4–6</span><span>6–8</span><span class="freed">8–10</span></div></div>
  <div class="coverage-row"><b>Unmap calls</b><div class="coverage-calls"><span style="width:10%">1</span><span style="width:22.5%">2.25</span><span style="width:22.5%">2.25</span><span style="width:22.5%">2.25</span><span style="width:22.5%">2.25</span></div></div>
</div>

<div class="coverage-case">
  <div class="coverage-head"><strong>3 MiB calls</strong><span>3 of 5 tables freed</span></div>
  <div class="coverage-row"><b>L3 tables</b><div class="coverage-tables"><span>0–2</span><span class="freed">2–4</span><span class="freed">4–6</span><span>6–8</span><span class="freed">8–10</span></div></div>
  <div class="coverage-row"><b>Unmap calls</b><div class="coverage-calls"><span style="width:10%">1</span><span style="width:30%">3</span><span style="width:30%">3</span><span style="width:30%">3</span></div></div>
</div>

<p class="coverage-note">Troughs at 2.5 and 3 MiB: call boundaries repeatedly meet 2 MiB table boundaries.</p>

<!-- Illustrative 10 MiB mapped IOVA span, not a data point from the 64 MiB sweep. Call ranges are shown from low to high IOVA; the first is the smaller remainder. With 2.25 MiB calls the boundaries are 0, 1, 3.25, 5.5, 7.75, 10 MiB. Only the 8–10 MiB L3 range lies wholly inside one call. With 3 MiB calls the boundaries are 0, 1, 4, 7, 10 MiB. The 2–4, 4–6, and 8–10 MiB L3 ranges each lie wholly inside one call. This isolates the unmap-boundary effect; actual table allocation can depend on IOVA and physical alignment. The trend from 2 to 4 MiB is not strictly monotonic because call boundaries sometimes line up and sometimes split table ranges. At 2.5 MiB, four calls span 10 MiB, exactly five L3 ranges. At 3 MiB, two calls span 6 MiB, exactly three L3 ranges. These periodic alignments create troughs in retained tables. A nearby size such as 3 MiB + 4 KiB shifts later boundaries away from alignment; in the 64 MiB experiment the 3 MiB point frees 21 L3 tables, while 3 MiB + 4 KiB frees 11. -->

---
class: plot-slide zoom-slide
---

# Number of leaf mappings

<div class="panel-zoom panel-br" role="img" aria-label="Zoomed plot of 4 KiB and 2 MiB leaf entries at peak mapped memory"><img src="/assets/size_sweep_comparison.png" alt="" /></div>
<p class="plot-explainer">The same 64 MiB takes 16,384 small leaves or 32 aligned block leaves.</p>

<!-- Most call sizes still need 16,384 individual 4 KiB leaves. At aligned 2 MiB and 4 MiB points, 32 block leaves cover the same 64 MiB payload. -->

---

<div class="section-slide">
  <h1>Experiment 2,<br>address alignment</h1>
</div>

<!-- Section divider for the IOVA-alignment experiment. -->

---
class: experiment-setup-slide
---

# IOVA alignment sweep

<div class="experiment-setup">
  <section>
    <h2>Fixed</h2>
    <ul>
      <li>64 MiB mapped in 32 × 2 MiB calls</li>
      <li>Physical addresses: 2 MiB aligned</li>
      <li>Separate 4 MiB IOVA slot for each call</li>
    </ul>
  </section>
  <section>
    <h2>Varied</h2>
    <ul><li>2 MiB-aligned IOVAs: 0 → 32 calls; others offset 4 KiB</li></ul>
  </section>
</div>

<!-- This controlled experiment maps 64 MiB in 32 calls of 2 MiB. Every physical address is 2 MiB aligned; the other IOVAs are offset by 4 KiB. Each call has a fixed 4 MiB IOVA slot, so mappings do not share L3 tables. -->

---
class: plot-slide
---

# IOVA alignment results

<img class="four-panel-plot" src="/assets/iommu_alignment_comparison.png" alt="Four-panel plot showing page-table memory and leaf counts as the share of 2 MiB-aligned IOVAs increases" />
<p class="plot-explainer">Each additional aligned call avoids two L3 tables, saving 8 KiB.</p>

<!-- The controlled experiment keeps 64 MiB mapped in 32 calls of 2 MiB, with all physical starts 2 MiB aligned. It varies the number of 2 MiB-aligned IOVAs from 0 to 32. Each misaligned IOVA starts 4 KiB past the boundary in its own 4 MiB slot. -->

---

# A 4 KiB IOVA shift changes the result

<p class="context-line">32 calls · 2 MiB each · 64 MiB mapped</p>

<div class="number-pair">
  <div><strong>268 KiB</strong><span>no IOVAs aligned</span></div>
  <div><strong>12 KiB</strong><span>all IOVAs aligned</span></div>
</div>

<p class="foot-line">Page-table memory after unmapping</p>

<!-- A misaligned 2 MiB call spans two L3 tables and needs 512 individual 4 KiB leaves. With no aligned calls, the run allocates 67 tables occupying 268 KiB. With all calls aligned, it retains only L0, L1, and L2, occupying 12 KiB. Peak and final table memory overlap in this experiment. -->

---

<div class="section-slide">
  <h1>Reality of buddy allocator</h1>
</div>

<!-- Section divider for physical-page availability and fragmentation. -->

---
class: code-slide
---

# Simulating memory pressure

```bash
stress-ng --vm 1 \
  --vm-bytes 128G \
  --vm-keep \
  --vm-populate \
  --vm-madvise nohugepage \
  --timeout 5m \
  --metrics-brief
```

<!-- The stress-ng command supplied by the user for the buddy-allocator experiment. It starts one VM worker, requests a 128 GiB allocation, keeps and populates pages, requests no huge pages, and runs for five minutes. Actual resident memory depends on machine capacity and allocation behavior. -->

---
class: plot-slide physical-plot-slide
---

# Large physical blocks disappear under pressure

<img class="physical-plot" src="/assets/memory_pressure.png" alt="Buddy allocator plot showing free memory and free capacity in blocks of at least 2 MiB falling during a memory-pressure run" />
<p class="plot-explainer">In this stress run, free capacity in ≥2 MiB blocks falls to zero.</p>

<!-- This plot is one stress-ng run using /proc/buddyinfo for Node 0's Normal zone. It shows free capacity in blocks of at least 2 MiB falling to zero. It is an illustration, not a general claim about every system. -->

---

<div class="statement-slide">
  <h1>IOVAs can be chosen.<br>Physical pages can fragment.</h1>
  <p>Both addresses must align for a 2 MiB block mapping.</p>
</div>

<!-- An IOVA allocator can choose an aligned address, but the physical backing must also be aligned. Large contiguous physical allocations can be scarce under memory pressure. -->

---

<div class="section-slide">
  <h1>Final Thoughts</h1>
</div>

---

<div class="statement-slide conclusion">
  <h1>Page tables are a leaky abstraction.</h1>
  <p>The caller needs to understand table layout to avoid hidden memory costs.</p>
</div>

<!-- The map/unmap API hides page-table mechanics, yet mapping size and address alignment affect table allocation and memory retained after unmap. -->

---
class: agenda-slide
---

# Solutions (?)

- Patch up these leaky abstractions like I did
- Or is it time for a new address translation technique?

<!-- The targeted unmap fix is one way to reduce an observed cost. The final question asks whether the limits of page-table-based translation call for a different technique. It is deliberately open-ended. -->
