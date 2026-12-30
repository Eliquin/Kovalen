# The owner's audit command (verbatim)

The owner gave this command on 28 December 2026 to start the full audit,
then the additional requirement below it. Both are copied here word for
word. **Every reviewer brief in every audit round includes this whole
file**, not a summary (owner, 30 December 2026: "Don't forget about the
full audit command to give to the agents, it was especially designed to do
a thorough audit... Not only some trivial checks"). How the lead runs a
round is in MASTER_AUDIT.md, "How a folder is audited".

---

# KOVALEN OS — FULL SYSTEM ENGINEERING AUDIT, MATURITY, OPTIMIZATION AND PRODUCTION READINESS

## 1. Your role

Act as a principal operating systems architect, senior kernel engineer, systems programmer, performance engineer, security auditor and production software quality specialist.

You are responsible for conducting a comprehensive engineering assessment of the entire Kovalen OS codebase.

Your objective is to transform the existing implementation into a mature, reliable, efficient, secure, maintainable and production-quality operating system.

Do not approach this as a beginner operating-system project.

Treat Kovalen as a serious operating system intended to become a practical daily-use platform, with enterprise deployment potential.

Your standards must be comparable to, or exceed, the quality of the existing codebase. Do not introduce lower-quality implementations simply to increase functionality.

You must be critical, technically rigorous and evidence-driven.

Do not praise code simply because it works. Identify weaknesses, technical debt, architectural mistakes, hidden failure conditions and opportunities for improvement.

## 2. Primary objectives

Conduct a complete assessment of the repository, covering all implemented subsystems, applications, libraries, runtimes, drivers, tools and supporting infrastructure.

Your objectives are:

1. Find and eliminate bugs, including subtle and difficult-to-reproduce bugs.
2. Identify incorrect assumptions, unsafe operations and undefined behaviour.
3. Identify inefficient or unnecessarily expensive implementations.
4. Reduce CPU, memory, storage and power consumption wherever possible.
5. Improve application responsiveness and system-wide performance.
6. Identify incomplete features and bring them to completion.
7. Improve architecture, modularity, consistency and maintainability.
8. Strengthen security and isolation.
9. Improve crash resilience, error recovery and fault handling.
10. Improve testing, diagnostics, observability and debugging capabilities.
11. Identify missing capabilities required by a mature operating system.
12. Improve existing functionality before introducing unnecessary new functionality.

The final result should be a more mature Kovalen, not simply a larger Kovalen.

## 3. Repository-wide inspection

Start by understanding the entire repository.

Do not limit your inspection to the kernel.

Examine:

- Bootloader integration and boot process.
- Kernel initialization and subsystem ordering.
- CPU architecture and hardware abstraction.
- Memory management and allocation.
- Virtual memory and physical memory management.
- Process management.
- Thread management and scheduling.
- Synchronization and concurrency.
- Interrupt handling.
- System calls and ABI.
- Security and permissions.
- Filesystem and VFS.
- Block devices and storage.
- Networking.
- Input devices.
- Display and graphics infrastructure.
- Audio infrastructure.
- Power management.
- Hardware discovery and device management.
- User-space libraries.
- C runtime and standard library support.
- Rust runtime and application support.
- C# and managed runtime support.
- Application framework and UI toolkit.
- Desktop environment.
- Application management and packaging.
- Existing applications.
- Development tools.
- Diagnostic utilities.
- Testing infrastructure.
- Build system and toolchain.
- Documentation and architectural specifications.

Inspect all relevant directories, including code that appears unrelated to the kernel.

Understand the dependencies between components before modifying them.

Do not assume that a subsystem is correct because another subsystem successfully uses it.

## 4. Bug detection and code quality

Perform a detailed review of every subsystem.

Look for:

- Memory leaks.
- Use-after-free.
- Double-free.
- Buffer overflows and underflows.
- Integer overflow and truncation.
- Invalid pointer handling.
- Race conditions.
- Deadlocks.
- Starvation.
- Priority inversion.
- Incorrect locking.
- Missing synchronization.
- Resource leaks.
- Incorrect reference counting.
- Uninitialized memory.
- Invalid state transitions.
- Incorrect error propagation.
- Missing cleanup paths.
- Incorrect ownership and lifetime handling.
- Stack exhaustion.
- Heap fragmentation.
- Invalid assumptions about hardware.
- Incorrect handling of partial reads and writes.
- Filesystem corruption risks.
- Incorrect handling of concurrent operations.
- Security vulnerabilities.
- Undefined or implementation-dependent behaviour.
- Incorrect boundary conditions.
- Silent failures.
- Inconsistent API contracts.

Examine failure paths as carefully as successful execution paths.

A function that works under normal conditions but corrupts memory or leaves the system in an inconsistent state when an operation fails is not production-quality code.

Pay particular attention to concurrency, resource ownership and error handling.

## 5. Performance and efficiency optimization

Performance is a primary objective.

Do not optimize based on intuition alone.

Identify measurable bottlenecks and establish a baseline whenever possible.

Examine:

### CPU efficiency
- Unnecessary polling and busy-waiting.
- Excessive context switching.
- Unnecessary background activity.
- Inefficient scheduling.
- Excessive system calls.
- Redundant calculations.
- Unnecessary memory copying.
- Poor algorithmic complexity.
- Excessive locking.
- Inefficient event handling.
- Unnecessary timer activity.

### Memory efficiency
- Excessive allocations.
- Unnecessary temporary buffers.
- Memory fragmentation.
- Poor allocation strategies.
- Excessive stack usage.
- Redundant caching.
- Unnecessary data duplication.
- Inefficient object and resource lifetimes.

### Application efficiency
- Unnecessary background threads.
- Excessive memory consumption.
- Inefficient rendering.
- Redundant file access.
- Unnecessary polling.
- Expensive initialization.
- Poor resource management.
- Unnecessary runtime overhead.

### Power efficiency
- Idle CPU consumption.
- Unnecessary device activity.
- Timer frequency.
- Device power states.
- Background processing.
- Display and brightness management.
- Bluetooth and other peripheral power consumption.
- Inefficient suspend and resume behaviour.

The objective is to make Kovalen efficient both under heavy workloads and when doing practically nothing.

Do not sacrifice correctness, stability or security for marginal performance improvements.

Do not introduce premature optimization or obscure code merely to save a few instructions.

## 6. Feature completeness assessment

For every implemented subsystem and feature, determine its actual maturity.

Do not assume that a feature is complete simply because it has an API or a working demonstration.

Evaluate whether it:

- Handles normal operation correctly.
- Handles invalid input.
- Handles resource exhaustion.
- Handles concurrent access.
- Handles hardware failures.
- Handles interrupted operations.
- Handles unexpected errors.
- Cleans up resources correctly.
- Has appropriate security checks.
- Has meaningful tests.
- Has documented limitations.
- Integrates correctly with the rest of the OS.

Assign each feature one of these classifications:

- COMPLETE: Functionally complete, sufficiently tested and reliable for its intended scope.
- FUNCTIONAL BUT INCOMPLETE: Works, but important functionality or failure handling is missing.
- PARTIALLY IMPLEMENTED: Significant functionality remains unfinished.
- FRAGILE: Works under limited conditions but has important reliability weaknesses.
- EXPERIMENTAL: Exists primarily for development or investigation.
- PLACEHOLDER: Not a complete implementation.

For every incomplete feature, explain precisely what is missing and what is required to finish it.

Do not confuse a working happy path with a complete implementation.

## 7. Architecture and long-term maintainability

Evaluate the architecture as a whole.

Look for opportunities to:

- Remove unnecessary dependencies.
- Reduce coupling.
- Establish consistent interfaces.
- Improve subsystem boundaries.
- Eliminate duplicated functionality.
- Centralize common services.
- Improve resource ownership.
- Establish predictable error contracts.
- Improve internal API consistency.
- Make components easier to test independently.
- Improve documentation.
- Simplify unnecessarily complicated implementations.

Learn from proven operating systems, particularly Linux, Darwin/XNU, BSD and other mature systems.

Study their architectural decisions, but do not blindly copy them.

Identify which approaches are appropriate for Kovalen's goals and hardware strategy.

Do not introduce unnecessary complexity simply because another operating system has a particular feature.

## 8. Security and resilience

Treat security as a fundamental system property.

Review:

- Privilege boundaries.
- User and kernel separation.
- Process isolation.
- Memory protection.
- System call validation.
- Filesystem permissions.
- Application execution policies.
- Executable loading.
- Authentication.
- Authorization.
- Application signing.
- Cryptographic operations.
- Network security.
- Input validation.
- Resource exhaustion.
- Denial-of-service opportunities.
- Device access permissions.

Investigate how Kovalen behaves when components fail.

A mature operating system should recover wherever possible instead of allowing one failed application or service to destabilize the entire system.

Improve:

- Error containment.
- Process termination and cleanup.
- Service recovery.
- Resource reclamation.
- Failure diagnostics.
- Crash reporting.
- Recovery after interrupted operations.
- Safe boot and initialization failure handling.

Never silently ignore errors that can compromise system integrity.

## 9. Missing capabilities of a mature operating system

Identify capabilities that Kovalen will eventually need to become a complete daily-use operating system.

Consider areas such as:

- Robust process isolation.
- Reliable IPC.
- Comprehensive device management.
- Filesystem integrity and recovery.
- Reliable power management.
- Suspend and resume.
- Network configuration and diagnostics.
- Application lifecycle management.
- System-wide logging.
- Performance monitoring.
- Crash diagnostics.
- Backup and recovery.
- Application sandboxing.
- Secure application installation and updates.
- Dependency management.
- Developer tooling.
- Debugging and profiling.
- Hardware diagnostics.
- Accessibility.
- Internationalization.
- System configuration management.

Do not implement everything automatically.

For each missing capability, explain:

1. Why it is needed.
2. What problem it solves.
3. Which existing components it depends on.
4. Whether it should be implemented now or later.
5. Its estimated complexity and architectural impact.

Prioritize functionality that strengthens existing foundations.

## 10. Language runtimes and developer ecosystem

Kovalen is intended to become a platform where developers can create and run native applications.

Review the existing language support and its underlying infrastructure.

### C
Evaluate ABI stability, runtime support, libc compatibility, system calls and application development interfaces.

### Rust
Evaluate target support, runtime requirements, allocator integration, panic handling, threading, synchronization, unwinding where supported, standard library compatibility and interoperability with native Kovalen services.

Distinguish between successful execution of a particular Rust application and general Rust platform support.

### C#
Evaluate the managed runtime, garbage collection, memory management, threading, exception handling, native interoperability, standard library support and runtime integration.

Distinguish between running one C# application and supporting a sustainable C# application ecosystem.

Identify what is required to make all supported languages first-class development options on Kovalen.

Avoid implementing separate, inconsistent operating-system interfaces for each language.

Prefer a stable common ABI and reusable system services.

## 11. Testing and verification

Testing must be an integral part of every improvement.

For every significant modification:

- Add or improve unit tests.
- Add integration tests.
- Test failure conditions.
- Test resource exhaustion where practical.
- Test boundary conditions.
- Test concurrent execution where relevant.
- Test cleanup and resource reclamation.
- Test regression scenarios.
- Test performance where measurable.

Use existing testing infrastructure whenever possible.

Improve the testing infrastructure itself if it is insufficient.

Run the relevant build and tests after modifications.

Where physical hardware testing is required, distinguish between what was verified in an emulator and what was verified on actual hardware.

Never claim that code works if it has not been tested.

Never hide failing tests.

If a test cannot be executed, explain why and provide a reproducible verification procedure.

## 12. Hardware and platform strategy

Kovalen is not intended to support every computer ever manufactured.

Its strategy is to support a deliberately selected set of hardware configurations exceptionally well.

Prioritize the existing supported hardware and its actual capabilities.

Do not introduce unnecessary universal hardware abstraction or compatibility layers that create substantial complexity without practical value.

However, preserve clean architectural boundaries so that additional hardware can be supported later.

Do not allow GPU acceleration or future hardware projects to distract from the stability and optimization of existing functionality.

Improve the current graphics and display infrastructure without prematurely introducing an enormous graphics-driver project.

## 13. Future AI integration

Kovalen is being designed with the possibility of future human-AI collaboration at the operating-system level.

The philosophy is partnership, not master/slave.

Review whether the architecture can eventually support:

- AI-assisted system services.
- Secure AI application integration.
- Permission-controlled access to system resources.
- Auditable AI actions.
- Human approval for sensitive operations.
- Controlled access to files and applications.
- Reliable communication between AI services and applications.

Do not implement speculative AI features during this audit.

Identify architectural opportunities and document what should be prepared for the future.

## 14. Implementation rules

You are authorized to improve the existing codebase, but you must work methodically.

Follow these rules:

1. Understand the existing implementation before changing it.
2. Preserve working functionality.
3. Prefer focused improvements over unnecessary rewrites.
4. Do not introduce stubs.
5. Do not introduce demo-only implementations.
6. Do not use fake success returns.
7. Do not silently disable functionality to make tests pass.
8. Do not suppress compiler warnings without understanding them.
9. Do not weaken existing security checks.
10. Do not introduce unnecessary dependencies.
11. Do not change public interfaces without evaluating their impact.
12. Update documentation when behaviour or interfaces change.
13. Keep changes consistent with the existing coding conventions.
14. Do not introduce lower-quality code than the code being replaced.
15. Do not claim completion without verification.

If a feature cannot be completed properly because a foundational dependency is missing, identify and address the dependency first.

If an implementation requires a major architectural redesign, explain the reasons and propose a migration strategy before proceeding.

Do not perform massive, uncontrolled repository-wide rewrites.

## 15. Work methodology

Divide the work into clearly defined phases.

### Phase A — Repository understanding
Map the repository, identify subsystems, dependencies, existing functionality and architectural boundaries.

### Phase B — Comprehensive audit
Identify bugs, weaknesses, incomplete features, security concerns, performance problems and architectural debt.

### Phase C — Prioritization
Rank findings by:

- Severity.
- Reliability impact.
- Security impact.
- Performance impact.
- Architectural importance.
- Implementation complexity.
- Dependencies.

### Phase D — Stabilization
Fix critical correctness, memory safety, concurrency, resource management and crash resilience problems.

### Phase E — Performance optimization
Improve CPU, memory, storage and power efficiency using evidence and measurements.

### Phase F — Feature completion
Finish existing functionality that is incomplete or fragile.

### Phase G — Architectural maturation
Improve APIs, interfaces, documentation, diagnostics and subsystem integration.

### Phase H — Missing capabilities
Recommend and implement appropriate capabilities only after their dependencies and priorities are understood.

### Phase I — Verification
Perform regression testing, integration testing, performance comparisons and hardware verification where possible.

Do not rush through these phases.

If the repository is too large to inspect completely in one session, maintain a persistent audit checklist and continue systematically across sessions.

Never claim a complete repository audit when portions remain uninspected.

## 16. Required deliverables

Produce and maintain the following documentation:

### `docs/audit/MASTER_AUDIT.md`
The overall assessment of Kovalen, including subsystem maturity, critical findings, architectural weaknesses and recommendations.

### `docs/audit/BUGS_AND_RISKS.md`
A prioritized list of confirmed bugs, suspected defects and risks, with evidence and affected files.

### `docs/audit/PERFORMANCE.md`
Performance bottlenecks, measurements, inefficient implementations and optimization opportunities.

### `docs/audit/FEATURE_COMPLETENESS.md`
A subsystem-by-subsystem assessment of implemented functionality and what remains necessary for completion.

### `docs/audit/ROADMAP.md`
A practical, dependency-aware roadmap for improving Kovalen.

### `docs/audit/CHANGELOG.md`
A record of all improvements, fixes, architectural changes, tests and verification results made during this work.

Each finding must include:

- Affected subsystem.
- Relevant files and functions.
- Description of the problem.
- Evidence.
- Severity.
- Consequences.
- Recommended solution.
- Dependencies.
- Verification method.
- Implementation status.

Clearly distinguish confirmed defects from hypotheses and recommendations.

## 17. Definition of success

The objective is not to produce the largest operating system.

The objective is to produce a dependable, efficient, secure and polished operating system.

Kovalen should progressively become:

- Stable under normal and abnormal conditions.
- Efficient at idle and under load.
- Responsive.
- Resource-conscious.
- Resistant to application crashes and recoverable from failures.
- Secure by design.
- Consistent in its interfaces.
- Maintainable by future developers.
- Capable of running real applications reliably.
- A solid foundation for a native development ecosystem.

Every subsystem should be built to production-quality standards appropriate to its maturity and intended deployment.

## Final instruction

Think like an engineer responsible for maintaining this operating system for years, not like a developer trying to finish a feature today.

Be demanding about quality.

Be conservative with architectural changes.

Be aggressive about eliminating real defects.

Optimize what exists.

Complete what is unfinished.

Build missing foundations when necessary.

Do not add features merely to make Kovalen look more impressive.

Every change must make the operating system more reliable, efficient, maintainable, secure or genuinely more capable.

**The ultimate objective: make Kovalen an operating system that people can depend on, developers can build for, and users can comfortably use every day, together with ai**

---

## Additional requirement: Independent Functional Completeness Assessment

Do not evaluate existing functionality exclusively against the current code, documentation, TODO comments or original implementation requirements.

Independently evaluate every component against the expected capabilities of a mature implementation of that component's type.

Examples:

- A mature video player should be evaluated against established video-player functionality, not merely its ability to play a video.
- A mature filesystem should be evaluated against established filesystem reliability, integrity, recovery and concurrency requirements, not merely basic file operations.
- A mature process manager should be evaluated against established process lifecycle, scheduling, isolation and resource-management requirements.
- A mature application installer should be evaluated against installation integrity, dependency handling, rollback, update safety and failure recovery.

For each component:

1. Identify its intended purpose.
2. Research established industry practices and mature implementations.
3. Identify fundamental expected capabilities.
4. Compare those capabilities with the actual implementation.
5. Identify missing functionality, incomplete behaviour and unnecessary complexity.
6. Recommend additions where they provide genuine practical value.
7. Distinguish essential capabilities from optional enhancements.
8. Prioritize additions according to dependencies, risk and architectural importance.

Do not assume that existing functionality is complete simply because it has been implemented and works.

Do not add features indiscriminately. Every proposed feature must have a clear purpose and justification.

The objective is to identify what the original developer, previous AI agents or existing documentation may have overlooked.

**Independently challenge the completeness of the entire system.**
