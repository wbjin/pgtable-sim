# Performance Optimization Notes

I spent a little bit of trying optimizing the performance of the sim. Here are
some notes I took down as I went through them in chronological order.

1. Removing std::format
```bash
- 72.06%     1.85%  sim.out  sim.out               [.] pgtable_sim::Trace::record_jsonl(pgtable_sim::TraceEvent const&)
- 70.21% pgtable_sim::Trace::record_jsonl(pgtable_sim::TraceEvent const&)
  - 17.55% std::__format::_Scanner<char>::_M_scan()
    - 13.21% std::__format::_Formatting_scanner<std::__format::_Sink_iter<char>, char>::_M_format_arg(unsigned long)
    - 1.53% std::__format::_Formatting_scanner<std::__format::_Sink_iter<char>, char>::_M_on_chars(char const*)
  - 17.42% std::__format::_Iter_sink<char, std::back_insert_iterator<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > > >::_M_overflow()
    - 2.47% operator new(unsigned long)
      1.30% cfree
  - 17.34% std::vformat[abi:cxx11](std::basic_string_view<char, std::char_traits<char> >, std::basic_format_args<std::basic_format_context<std::__format::_Sink_iter<char>, char> >)
    - 12.82% std::__format::_Scanner<char>::_M_scan()
      1.12% std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_mutate(unsigned long, unsigned long, char const*, unsigned long)
  - 12.78% std::ostream::write(char const*, long)
    0.90% cfree
```
There were some easy wins early on by removing dependencies on things like
`std::format`. I'm not sure what `std::format` does but I changed it out for a
function that uses `std::to_chars` instead and appends strings to the end of a
`std::string` to format the jsonl outputs.

2. Preallocating a larger `std::string`

```bash
 Performance counter stats for '/tmp/tmp.wdteXXWagr/sim.out /tmp/tmp.wdteXXWagr/input /tmp/tmp.wdteXXWagr/output' (5 runs):

          1,343.45 msec task-clock                       #    0.987 CPUs utilized               ( +-  3.55% )
               181      context-switches                 #  134.728 /sec                        ( +- 97.21% )
                 3      cpu-migrations                   #    2.233 /sec                        ( +-120.00% )
            21,180      page-faults                      #   15.765 K/sec                       ( +-  0.00% )
     2,989,385,755      cycles                           #    2.225 GHz                         ( +-  0.41% )
     6,321,861,243      instructions                     #    2.11  insn per cycle              ( +-  0.11% )
     1,242,966,394      branches                         #  925.208 M/sec                       ( +-  0.10% )
         1,599,821      branch-misses                    #    0.13% of all branches             ( +-  0.86% )

            1.3606 +- 0.0529 seconds time elapsed  ( +-  3.89% )
```

```bash
-   48.19%     3.62%  sim.out  sim.out               [.] pgtable_sim::Trace::record_jsonl(pgtable_sim::TraceEvent const&)                                                                                                               
   - 44.57% pgtable_sim::Trace::record_jsonl(pgtable_sim::TraceEvent const&)
      - 24.03% std::ostream::write(char const*, long)
         - 21.23% std::basic_filebuf<char, std::char_traits<char> >::xsputn(char const*, long)
            - 20.38% writev
               - 19.66% entry_SYSCALL_64_after_hwframe
                  - 19.57% do_syscall_64
                     - 19.47% x64_sys_call
                        - 19.45% __x64_sys_writev
           0.77% std::basic_streambuf<char, std::char_traits<char> >::xsputn(char const*, long)
        12.65% void pgtable_sim::(anonymous namespace)::append_number<unsigned long>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, std::char_traits<char> >, unsigned long)
        1.99% void pgtable_sim::(anonymous namespace)::append_number<int>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, std::char_traits<char> >, int)
        1.25% cfree
      - 1.23% operator new(unsigned long)
           malloc
        0.75% 0x790049f917c0                                                                                
```

Pre reserving the string saved a lot of time on the `append_number<int>`
instance but the `append_number<unsigned long>` instance was taking a
significant amount of time still. Before I addressed that, I wanted to address
the `std::ostream::write`. At this point I was still writing to the output
stream every time there was a trace event. I wanted to avoid doing something
fancier like `mmaping` the file and writing into a buffer so instead I tried
batching the write calls to write out multiple trace events at a time.

3. Batching `std::ostream::write`s
```bash
 Performance counter stats for '/tmp/tmp.wdteXXWagr/sim.out /tmp/tmp.wdteXXWagr/input /tmp/tmp.wdteXXWagr/output' (5 runs):

          1,186.70 msec task-clock                       #    0.995 CPUs utilized               ( +-  3.46% )
                 5      context-switches                 #    4.213 /sec                        ( +- 27.28% )
                 0      cpu-migrations                   #    0.000 /sec
            21,220      page-faults                      #   17.881 K/sec                       ( +-  0.00% )
     2,751,781,195      cycles                           #    2.319 GHz                         ( +-  0.34% )
     6,002,933,608      instructions                     #    2.18  insn per cycle              ( +-  0.11% )
     1,189,806,377      branches                         #    1.003 G/sec                       ( +-  0.09% )
         1,231,490      branch-misses                    #    0.10% of all branches             ( +-  9.01% )

            1.1926 +- 0.0409 seconds time elapsed  ( +-  3.43% )
```
There were slight improvements (~0.2) seconds but I was still sepnding a lot of
time in the write syscalls.

4. Decreasing trace data sizes
I really wanted to avoid adding additional complexity to the tracing logic so
instead of trying to get around the `writev` syscalls, I opted to try and
reduce the amount of data actual written to the output files. Initially, I
simplified the output format from jsonl lines to simpler encodings indicating
the type of trace event (table allocation, mapping creation, mapping removal,
etc) in a single character and subsequent numbers separated by spaces. This
reduced the size of each trace event from aroudn 120 bytes per event for JSONL
format to around 33 bytes with the simplified format. This improved runtime a
noticeable amount by around 200 ms.
```bash
 Performance counter stats for './profile/sim.out profile/input profile/output --format text' (5 runs):

            922.39 msec task-clock                       #    0.994 CPUs utilized               ( +-  5.51% )
                 2      context-switches                 #    2.168 /sec                        ( +- 48.48% )
                 0      cpu-migrations                   #    0.000 /sec
            21,220      page-faults                      #   23.005 K/sec                       ( +-  0.00% )
     2,157,118,120      cycles                           #    2.339 GHz                         ( +-  0.33% )
     4,754,232,431      instructions                     #    2.20  insn per cycle              ( +-  0.16% )
       946,289,359      branches                         #    1.026 G/sec                       ( +-  0.14% )
           499,662      branch-misses                    #    0.05% of all branches             ( +-  9.15% )

            0.9282 +- 0.0508 seconds time elapsed  ( +-  5.47% )
```

```bash
+   40.03%     0.82%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)
-   31.54%     2.66%  sim.out  sim.out               [.] pgtable_sim::Trace::record(pgtable_sim::TraceEvent)
   - 28.88% pgtable_sim::Trace::record(pgtable_sim::TraceEvent)
      - 18.57% pgtable_sim::Trace::record_text(pgtable_sim::TraceEvent const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&)
           14.17% void pgtable_sim::(anonymous namespace)::append_number<unsigned long>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char,
           1.78% void pgtable_sim::(anonymous namespace)::append_number<int>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, std::char_t
           0.54% std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::push_back(char)
      + 4.93% pgtable_sim::Trace::write_batch()
        2.44% cfree
      + 1.83% operator new(unsigned long)
   + 2.66% _start
+   30.94%     3.06%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)::{lambda(unsigned long, unsigned long, unsigned long, bool)#1}::oper
+   21.16%     1.60%  sim.out  sim.out               [.] pgtable_sim::IOMMU::unmap(int, unsigned long, unsigned long)
+   18.85%     1.46%  sim.out  sim.out               [.] pgtable_sim::Trace::record_text(pgtable_sim::TraceEvent const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>
+   15.04%     1.96%  sim.out  sim.out               [.] pgtable_sim::IOMMU::record_completion(int, pgtable_sim::TraceOperation) const 
```

You can see that the relative time spent in the `Trace::record` function has
decreased a good amount. I considered exploring further reducing the trace data
payload to a binary encoding but decided against it as the actual reduction in
data sizes wouldn't be as large as the reduction from the JSONL format.
Instead, I decided to look into why the `append_number<unsigned long>` function
was taking much longer than the standard `int` version of the template
specialization. I was a litle confused at this initially because the assembly
output for both specializations in compiler explorer was nearly identical with
slight differences in the amount alloacted in the stack to handle the decimal
to string conversions. It turned out that this was simply due to most of my
data being encoded as `std::uint64_t` and the `append_number<unsigned long>`
specialization was just being called more often than the `int` version. Because
`perf record` is a sampling profiler and collects the amount of time spent in a
function, it just sees `append_number<unsigned long>` more often because it is
called more often.

5. Optimizing integral to string conversion

I wasn't quite convinced with the performance of `append_number` so I dug into
it a little more. Specifically `to_chars` which is whats actually converting
the integral to a decimal. I asked ChatGPT what `to_chars` does and how it can
be improved. It figured out that `to_chars` initially figures out if there is
enough space in the buffer passed into it to store the number it is trying to
convert. ChatGPT figured out that it could skip this step because it already
allocates a big enough buffer. ChatGPT wrote its own version of `to_chars`
without this check and was able to speed up the program slightly by around ~120
ms. Very impressive!

```bash
 Performance counter stats for './profile/sim.out profile/input profile/output --format text' (5 runs):

            794.63 msec task-clock                       #    0.993 CPUs utilized               ( +-  4.60% )
                 2      context-switches                 #    2.517 /sec                        ( +- 25.50% )
                 0      cpu-migrations                   #    0.000 /sec
            21,221      page-faults                      #   26.705 K/sec                       ( +-  0.00% )
     1,878,929,517      cycles                           #    2.365 GHz                         ( +-  0.06% )
     4,130,101,367      instructions                     #    2.20  insn per cycle              ( +-  0.03% )
       814,597,842      branches                         #    1.025 G/sec                       ( +-  0.02% )
           429,117      branch-misses                    #    0.05% of all branches             ( +-  1.29% )

            0.8001 +- 0.0365 seconds time elapsed  ( +-  4.56% )
```

```bash
+   35.89%     0.91%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)
+   27.98%     3.96%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)::{lambda(unsigned long, unsigned long, unsigned long, bool)#1}::oper
-   23.93%     1.10%  sim.out  sim.out               [.] pgtable_sim::Trace::record(pgtable_sim::TraceEvent)
   - 22.83% pgtable_sim::Trace::record(pgtable_sim::TraceEvent)
      - 16.11% pgtable_sim::Trace::record_text(pgtable_sim::TraceEvent const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&)
           10.03% void pgtable_sim::(anonymous namespace)::append_number<unsigned long>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char,
           1.77% void pgtable_sim::(anonymous namespace)::append_number<int>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, std::char_t
           0.98% std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::push_back(char)
      + 5.88% pgtable_sim::Trace::write_batch()
   + 1.10% _start
+   18.84%     1.83%  sim.out  sim.out               [.] pgtable_sim::IOMMU::unmap(int, unsigned long, unsigned long)                                              
```

You can see that the time spent in `append_number` has decreased. You may have
noticed that all of the optimizations were focused on the tracing
infrastructure. This is because I wanted to get the performance with tracing as
close the performance of the sim without tracing at all.
```bash
 Performance counter stats for './profile/sim.out profile/input profile/output --format text' (5 runs):

            638.92 msec task-clock                       #    0.991 CPUs utilized               ( +-  7.05% )
                 0      context-switches                 #    0.000 /sec
                 0      cpu-migrations                   #    0.000 /sec
            21,181      page-faults                      #   33.151 K/sec                       ( +-  0.00% )
     1,312,951,822      cycles                           #    2.055 GHz                         ( +-  0.89% )
     2,805,951,926      instructions                     #    2.14  insn per cycle              ( +-  0.24% )
       591,378,803      branches                         #  925.592 M/sec                       ( +-  0.20% )
           375,329      branch-misses                    #    0.06% of all branches             ( +- 28.48% )

            0.6450 +- 0.0456 seconds time elapsed  ( +-  7.06% )
```

6. Further reducing trace data

The final optimization to the tracing infrastructure (for now) was further
reducing what I was logging. I went back to the trace events I was logging and
only kept the ones that I would need for what I originally set out to do: how
empty page tables can occur at such high numbers. I completely removed the
logging for one type of trace event (`MappingChanged`) as well as things like
the sequence number and decided that if I absolutely needed it, I could use the
JSONL format.

```bash
 Performance counter stats for './profile/sim.out profile/input profile/output --format text' (5 runs):

            713.06 msec task-clock                       #    0.993 CPUs utilized               ( +-  4.93% )
                 1      context-switches                 #    1.402 /sec                        ( +- 37.42% )
                 0      cpu-migrations                   #    0.000 /sec
            21,225      page-faults                      #   29.766 K/sec                       ( +-  0.00% )
     1,675,836,133      cycles                           #    2.350 GHz                         ( +-  0.16% )
     3,600,523,021      instructions                     #    2.15  insn per cycle              ( +-  0.03% )
       725,546,189      branches                         #    1.018 G/sec                       ( +-  0.02% )
           454,185      branch-misses                    #    0.06% of all branches             ( +- 21.25% )

            0.7180 +- 0.0351 seconds time elapsed  ( +-  4.90% )
```

```bash
+   35.68%     0.99%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)
+   26.97%     4.56%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)::{lambda(unsigned long, unsigned long, unsigned long, bool)#1}::oper
-   17.32%     1.22%  sim.out  sim.out               [.] pgtable_sim::Trace::record(pgtable_sim::TraceEvent)
   - 16.10% pgtable_sim::Trace::record(pgtable_sim::TraceEvent)
      - 10.87% pgtable_sim::Trace::record_text(pgtable_sim::TraceEvent const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&)
           6.76% void pgtable_sim::(anonymous namespace)::append_number<unsigned long>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, s
           1.44% void pgtable_sim::(anonymous namespace)::append_number<int>(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, std::char_t
      + 3.92% pgtable_sim::Trace::write_batch()
        0.63% std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::push_back(char)
   + 1.22% _start
+   15.47%     2.09%  sim.out  sim.out               [.] pgtable_sim::IOMMU::record_completion(int, pgtable_sim::TraceOperation) const    
```

7. Avoiding `new`

Until now, I avoided the elephant in the room. The allocations in the hotpath with `new`.
```bash
-   35.68%     0.99%  sim.out  sim.out               [.] pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)
   - 34.70% pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)
      - 26.59% pgtable_sim::IOMMU::map(int, unsigned long, unsigned long, unsigned long)::{lambda(unsigned long, unsigned long, unsigned long, bool)#1}::operator()(unsigned long, unsigned long, unsined
         - 7.59% pgtable_sim::PageTable::create_child(unsigned long)
            - 3.48% std::pair<std::__detail::_Node_iterator<std::pair<unsigned long const, std::variant<std::unique_ptr<pgtable_sim::PageTable, std::default_delete<pgtable_sim::PageTable> >, pgtable_
               + 1.95% operator new(unsigned long)
                 0.83% std::_Hashtable<unsigned long, std::pair<unsigned long const, std::variant<std::unique_ptr<pgtable_sim::PageTable, std::default_delete<pgtable_sim::PageTable> >, pgtable_sim::P
            + 2.99% operator new(unsigned long)
         - 7.49% pgtable_sim::PageTable::create_mapping(unsigned long, unsigned long)
            - 6.90% std::pair<std::__detail::_Node_iterator<std::pair<unsigned long const, std::variant<std::unique_ptr<pgtable_sim::PageTable, std::default_delete<pgtable_sim::PageTable> >, pgtable_
               - 3.40% std::_Hashtable<unsigned long, std::pair<unsigned long const, std::variant<std::unique_ptr<pgtable_sim::PageTable, std::default_delete<pgtable_sim::PageTable> >, pgtable_sim::P
                  + 3.01% operator new(unsigned long)
               + 1.61% operator new(unsigned long)
....
+   11.00%     1.11%  sim.out  libstdc++.so.6.0.33   [.] operator new(unsigned long)                                                                                                                   ▒
+   10.54%     1.21%  sim.out  sim.out               [.] std::pair<std::__detail::_Node_iterator<std::pair<unsigned long const, std::variant<std::unique_ptr<pgtable_sim::PageTable, std::default_delet▒
+    9.77%     1.55%  sim.out  libc.so.6             [.] malloc
```

Just this snippet from `map` shows a lot. I spend around 11% of my program in
`new`. Mostly in `create_mapping` and `create_child` which are APIs to the
`PageTable` abstraction. This uses an `unordered_map` under the hood which
allocates whenever there is a call to `insert`.
