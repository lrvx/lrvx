# Configure CPU Affinity

!!! info "System-level (C++)"
    Thread pinning is configured in the C++ engine layer. Bindings (Python, Node.js, Codon) inherit whatever the host engine is configured with — there is no per-language API for this.

Pin threads to isolated CPU cores for lower, more predictable latency.

## When to Use

CPU affinity is useful when:
- You have dedicated hardware for trading
- You've isolated CPU cores from the OS scheduler
- You need sub-microsecond latency consistency

**Warning:** CPU affinity can *decrease* performance on shared or busy systems. Only use it when you control the entire system workload.

## 1. Enable at Build Time

```bash
cmake .. -DLRVX_ENABLE_CPU_AFFINITY=ON
```

This requires the NUMA library on Linux:
```bash
sudo apt install libnuma-dev  # Debian/Ubuntu
```

## 2. Isolate CPU Cores (System Setup)

Edit your kernel command line (e.g., `/etc/default/grub`):

```
GRUB_CMDLINE_LINUX="isolcpus=2,3,4,5 nohz_full=2,3,4,5 rcu_nocbs=2,3,4,5"
```

Then:
```bash
sudo update-grub
sudo reboot
```

Verify isolation:
```bash
cat /sys/devices/system/cpu/isolated
# Should show: 2-5
```

## 3. Configure EventBus Affinity

### Automatic Configuration

```cpp
#include "lrvx/book/bus/trade_bus.h"

TradeBus tradeBus;

// Auto-configure for market data workload
tradeBus.setupOptimalConfiguration(
    TradeBus::ComponentType::MARKET_DATA,
    /*enablePerformanceOptimizations=*/true
);
```

**Component types and their priority:**

| Type | Priority | Description |
|------|----------|-------------|
| `MARKET_DATA` | 90 | Market data buses (TradeBus, BookUpdateBus) |
| `EXECUTION` | 85 | Order execution bus |
| `STRATEGY` | 80 | Strategy processing threads |
| `RISK` | 75 | Risk management |
| `GENERAL` | 70 | Non-critical threads |

Higher priority components get first choice of isolated cores.

The numbers are defaults. Change them for the whole build with [CMake options](../build/feature-flags.md#capacity-and-priority-options), or for one bus with `realTimePriority` as [below](#per-bus-configuration).

### Manual Configuration

```cpp
#include "lrvx/util/performance/cpu_affinity.h"

using namespace lrvx::performance;

// Create affinity manager
auto cpuAffinity = createCpuAffinity();

// Get recommended core assignment
CriticalComponentConfig config;
config.preferIsolatedCores = true;
config.exclusiveIsolatedCores = true;

auto assignment = cpuAffinity->getNumaAwareCoreAssignment(config);

// Apply to bus
tradeBus.setCoreAssignment(assignment);

// Verify configuration
if (tradeBus.verifyIsolatedCoreConfiguration()) {
    std::cout << "Critical cores are isolated" << std::endl;
}
```

To choose the cores yourself, fill in the lists you need:

```cpp
CoreAssignment assignment;
assignment.marketDataCores = {2, 3};
assignment.executionCores = {4};

tradeBus.setCoreAssignment(assignment);  // Runs on cores 2 and 3
execBus.setCoreAssignment(assignment);   // Runs on core 4
```

A bus with no `AffinityConfig` takes the component type and priority of its listeners: `MARKET_DATA` for `TradeBus`, `BookUpdateBus` and `BarBus`, `EXECUTION` for `OrderExecutionBus`, and `GENERAL` at priority 80 for a bus with a listener type of your own. To use another type, call `setAffinityConfig` too, in either order: the cores you gave stay in force.

### Per-Bus Configuration

```cpp
// Different buses can use different core types
TradeBus::AffinityConfig tradeCfg;
tradeCfg.componentType = TradeBus::ComponentType::MARKET_DATA;
tradeCfg.enableRealTimePriority = true;
tradeCfg.realTimePriority = 90;
tradeCfg.enableNumaAwareness = true;
tradeCfg.preferIsolatedCores = true;

tradeBus.setAffinityConfig(tradeCfg);

OrderExecutionBus::AffinityConfig execCfg;
execCfg.componentType = OrderExecutionBus::ComponentType::EXECUTION;
execCfg.enableRealTimePriority = true;
execCfg.realTimePriority = 85;

execBus.setAffinityConfig(execCfg);
```

## 4. Core Assignment Structure

```cpp
struct CoreAssignment
{
  std::vector<int> marketDataCores;  // For market data processing
  std::vector<int> executionCores;   // For order execution
  std::vector<int> strategyCores;    // For strategy threads
  std::vector<int> riskCores;        // For risk management
  std::vector<int> generalCores;     // For non-critical threads
  bool hasIsolatedCores{false};      // True if system has isolated cores
  std::vector<int> allIsolatedCores; // All isolated cores
  std::vector<int> criticalCores;    // Every core above except the general ones
};
```

`setCoreAssignment` reads the isolated cores from the system if `allIsolatedCores` is empty.

## 5. NUMA Awareness

For multi-socket systems, use NUMA-aware assignment:

```cpp
auto assignment = cpuAffinity->getNumaAwareCoreAssignment(config);
```

This ensures:
- Threads run on cores near their memory
- Cross-socket memory access is minimized
- Cache coherency traffic is reduced

## 6. Disable Frequency Scaling

For consistent performance, disable CPU frequency scaling:

```cpp
cpuAffinity->disableCpuFrequencyScaling();
```

Or via system settings:
```bash
echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
```

## 7. Verify Configuration

```cpp
// Are the cores assigned to critical components isolated?
if (!tradeBus.verifyIsolatedCoreConfiguration()) {
    std::cerr << "Warning: critical cores are not isolated" << std::endl;
}

// Print assignment
auto assignment = tradeBus.getCoreAssignment();
if (assignment) {
    std::cout << "Market data cores: ";
    for (int c : assignment->marketDataCores) std::cout << c << " ";
    std::cout << std::endl;
}
```

That is the plan. The system can still refuse to pin a thread or to raise its priority, and the bus then runs on without it and logs a warning. Ask what each consumer got once `start()` has returned:

```cpp
tradeBus.start();

using lrvx::performance::PlacementOutcome;

auto placement = tradeBus.consumerPlacement(0);  // first subscriber
if (placement.pinning == PlacementOutcome::NOT_APPLIED) {
    std::cerr << "Not pinned to core " << placement.core << std::endl;
}
if (placement.realTime == PlacementOutcome::NOT_APPLIED) {
    std::cerr << "No real-time priority " << placement.realTimePriority << std::endl;
}
```

`placement.complete()` is false when anything the configuration asked for is missing. A `core` of -1 means that no core was left for the component type, which happens on a host with fewer cores than component types.

## 8. Full Example

```cpp
#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/book/bus/book_update_bus.h"
#include "lrvx/execution/bus/order_execution_bus.h"

int main()
{
    lrvx::init_timebase_mapping();

#if LRVX_CPU_AFFINITY_ENABLED
    auto cpuAffinity = lrvx::performance::createCpuAffinity();

    lrvx::performance::CriticalComponentConfig config;
    config.preferIsolatedCores = true;
    config.exclusiveIsolatedCores = true;

    auto assignment = cpuAffinity->getNumaAwareCoreAssignment(config);

    if (assignment.hasIsolatedCores) {
        std::cout << "Using isolated cores for critical components" << std::endl;
    }
#endif

    auto tradeBus = std::make_unique<TradeBus>();
    auto bookBus = std::make_unique<BookUpdateBus>();
    auto execBus = std::make_unique<OrderExecutionBus>();

#if LRVX_CPU_AFFINITY_ENABLED
    tradeBus->setupOptimalConfiguration(TradeBus::ComponentType::MARKET_DATA);
    bookBus->setupOptimalConfiguration(BookUpdateBus::ComponentType::MARKET_DATA);
    execBus->setupOptimalConfiguration(OrderExecutionBus::ComponentType::EXECUTION);
#endif

    // ... rest of setup and run
}
```

## Troubleshooting

### "NUMA library not found"

Install libnuma:
```bash
sudo apt install libnuma-dev  # Debian/Ubuntu
sudo yum install numactl-devel  # RHEL/CentOS
```

### Performance is worse with affinity

- Ensure cores are properly isolated (`cat /sys/devices/system/cpu/isolated`)
- Disable frequency scaling
- Verify you have enough isolated cores for all critical threads
- Check for IRQ affinity conflicts (`cat /proc/interrupts`)

### "the system refused real-time priority"

The bus logs this when a consumer thread could not get its SCHED_FIFO priority. The priority has to be 1 to 99 with the isolated core boost added, and the process needs the right to set it. Run as root or add capability:
```bash
sudo setcap cap_sys_nice+ep ./your_binary
```

Or run with:
```bash
sudo nice -n -20 ./your_binary
```

## See Also

- [Optimize Performance](optimize-performance.md) — More tuning options
- [Architecture Overview](../explanation/architecture.md) — Threading model
