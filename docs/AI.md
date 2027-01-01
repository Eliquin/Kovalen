# Kovalen human-AI computing environment

Architecture vision, requirements and development plan. Brought in by the owner on 14 December 2026. **Planning only: this document authorizes no code.** Its stage 0 is recording it here; the later stages wait until the gardening pass and the toolkit are done (PLAN.md).

Document status: Architecture proposal Implementation status: Planning only — no coding authorized by this document Scope: Long-term architectural preparation for native, secure human–AI collaboration in Kovalen Owner: Kovalen project Version: 1.0 Date: 14 December 2026

## 1. Executive summary

Kovalen is intended to become more than a conventional desktop operating system with an AI assistant added on top. Its long-term direction is to provide a secure, dependable computing environment in which humans and AI systems can work together as first-class participants.

The goal is not to give AI unrestricted control of a computer, nor to make the operating system dependent on an AI service. The goal is to provide consistent operating-system services and carefully controlled interfaces through which AI applications and agents can assist users, operate tools, collaborate on work, and use hardware resources under explicit permissions.

This document records the vision, design principles, requirements, architectural boundaries, dependencies, risks, and a staged roadmap. It is a planning document, not an instruction to begin implementation.

Core principle:

> Design the foundations now so that human–AI collaboration can be implemented later without compromising Kovalen's security, reliability, performance, or independence.

## 2. Vision and product position

### 2.1 Vision

Kovalen will provide a shared computing environment for people and AI systems. Humans remain the owners and decision-makers for their devices and data. AI systems can become capable collaborators, but only within clear, inspectable and revocable boundaries.

The system should support different models, providers and locally hosted AI systems. It should not be tied to one company, model format, cloud service or assistant.

### 2.2 What this is — and is not

Kovalen aims to be:

- An operating system with deliberate support for AI workloads and agents.
- A platform where applications can expose useful, permission-controlled capabilities to AI.
- A system where users can understand what an AI process can access and what it has done.
- A platform that can support local, remote, hybrid and offline AI operation.
- A conventional, useful operating system even when AI is unavailable.

Kovalen is not intended to be:

- An operating system that requires an AI service to boot or function.
- A system that gives an AI unrestricted administrator or kernel access.
- A platform locked to one model vendor or cloud provider.
- A design that assumes current AI systems are conscious, sentient or have human-like needs.
- A reason to weaken existing process isolation, user consent or data protection.

### 2.3 Target users

The design should accommodate:

- Individuals using AI as a personal assistant or collaborator.
- Developers using AI tools inside their development environment.
- Applications that use AI for specific, bounded tasks.
- Organizations that require policy, auditability and controlled deployment.
- Users who prefer local models, offline operation or no AI integration at all.

## 3. Foundational design principles

**P1** Human control and user sovereignty The user owns the device, controls permissions, and can inspect, pause, disable or remove AI services. High-impact actions require appropriate user authorization.

**P2** Least privilege AI processes receive only the permissions required for a specific task. No implicit administrator access. Permissions are scoped, time-limited where appropriate, and revocable.

**P3** Isolation by default AI agents, models, tools and third-party integrations run outside the kernel in isolated processes or sandboxes. A compromised agent must not automatically compromise the OS or unrelated user data.

**P4** Model and provider neutrality The OS defines stable interfaces and capability contracts, not dependence on a particular model, vendor, API or inference engine.

**P5** Offline-first resilience Core OS functions remain available without a network connection or AI model. Local AI should be possible, but not mandatory.

**P6** Transparency and auditability Users can discover which AI service is active, which model/provider it uses, what permissions it holds, what resources it consumes, and what actions it has performed.

**P7** Explicit data boundaries Context, memory, files, credentials and application data have defined owners and access rules. Data is not silently copied into persistent AI memory or sent to remote services.

**P8** Predictable resource management AI workloads must respect CPU, memory, GPU/NPU, storage, network, thermal and battery limits. They must not starve interactive or critical system workloads.

**P9** Application interoperability Applications may expose capabilities through documented interfaces. AI integration must not require every application to implement a different proprietary agent protocol.

**P10** Reliability before autonomy The system should progress from read-only assistance to bounded actions and only then to more autonomous workflows. More autonomy requires stronger safeguards and testing.

**P11** Accessibility and human usability AI features should improve accessibility and usability without becoming mandatory or obstructing users who prefer direct control.

**P12** Secure failure If an AI process crashes, hangs, loses network access, produces invalid output or exceeds a resource limit, the OS must remain stable and the user must retain control.

### 3.1 The working standard: a home for both (owner, 15 December 2026)

Kovalen is named after the covalent bond: two partners share, neither owns the other, and the bond can be seen and broken. The owner set this as the standard for ALL future work, not only the AI layer. Every interface, service and app is built so that it serves a person and an AI agent equally well:

- **Honest, machine-readable state.** What runs, what is connected, what changed and why can be read by a program in a versioned record, not only by a person on a screen (the G7 network status record is the model).
- **Clear refusals.** An error says which rule and which right refused it, so an agent can explain it to the person instead of guessing (`firewall explain` is the model).
- **Stable, documented contracts.** Interfaces are frozen and checked; behaviour is written down next to the code.
- **Narrow, explicit permissions.** Every right is granted for a purpose and can be seen and taken back; identity is checked by the kernel, not claimed.
- **Undo and recovery.** Saves survive power cuts, services restart, the network can be switched off: mistakes, a person's or an agent's, cost little.
- **The person keeps a real view and a real hand.** Whatever an agent does can be seen, limited, paused, stopped and undone without its cooperation. Trust is built in small, checked steps, both ways; this does not weaken as agents grow more capable - it matters more.

A design that is good for the agent at the person's expense, or the reverse, is wrong. This is built in from the start because retrofitting it into a system not designed for it is far harder.

## 4. Architectural overview

The proposed architecture has several logical layers. These are conceptual boundaries, not a final implementation design.

### 4.1 Kovalen kernel and core OS

Responsibilities:

- CPU scheduling and process lifecycle.
- Virtual and physical memory management.
- Process isolation and privilege boundaries.
- IPC and synchronization primitives.
- Filesystems, storage and device management.
- Networking and security enforcement.
- Timers, power management and resource accounting.

The kernel should remain general-purpose. It should not contain model-specific logic, agent planning logic, prompt processing or application-level AI policy.

Potential future requirements:

- Reliable per-process resource accounting and limits.
- Strong process identity and capability-based access where practical.
- Secure IPC with peer identity and access checks.
- Support for sandboxing and resource groups.
- Well-defined device interfaces for accelerators.
- Auditable permission enforcement.

### 4.2 Shared OS service layer

This layer provides common services to human applications and AI applications:

- Process and service management.
- IPC and message transport.
- Filesystem and document access.
- Credential and secret management.
- Permission and consent services.
- Notifications and user-presence interaction.
- Networking and remote-service access.
- Resource monitoring and scheduling controls.
- Logging and audit events.

AI must use these services rather than bypassing them.

### 4.3 AI runtime and orchestration layer

A future user-space service responsible for managing AI workloads and agent execution.

Possible responsibilities:

- Discover and manage installed AI runtimes.
- Load or connect to models through provider adapters.
- Start, stop, pause and supervise agents.
- Provide task-scoped identity and permissions.
- Broker access to approved tools.
- Enforce execution timeouts and resource limits.
- Track task state and report actions.
- Support local, remote and hybrid inference.
- Expose stable APIs to applications.

This service must not be a single point of failure for the OS. If it stops, ordinary applications and core system functions continue working.

### 4.4 Model and inference adapters

Adapters isolate the rest of Kovalen from model-specific interfaces.

Requirements:

- Support multiple local inference engines over time.
- Support remote providers through explicit user configuration.
- Normalize basic request, response, cancellation and error handling.
- Expose model capabilities and limitations without assuming all models support the same features.
- Keep provider credentials in the OS credential service, not in application configuration files or agent prompts.
- Make provider replacement possible without rewriting applications.

Model execution and agent orchestration are separate concerns. A model produces outputs; an agent runtime decides whether and how to use tools under policy.

### 4.5 Agent and tool execution environment

Agents should execute in restricted user-space environments.

A tool is a named capability with a documented input/output contract and permission requirement. Examples may include:

- Search approved files.
- Read a selected document.
- Create or edit a document in an approved location.
- Query system status.
- Build or test a project.
- Interact with an application through its published API.

Tool execution must be mediated by the OS or a trusted broker. An agent should not gain broad filesystem, network or process access merely because one tool needs a narrow capability.

### 4.6 Human interface and applications

The desktop and applications remain usable without AI.

Possible future user-facing features:

- A clear AI activity and permission center.
- Task approvals and confirmation prompts.
- Visible indication when an AI is reading, editing, transmitting or executing something.
- Shared workspaces for a person and an agent.
- Application-specific AI capabilities.
- A history of actions and changes, with undo or rollback where feasible.
- Controls to pause, cancel or terminate an agent.

The interface must distinguish suggestions from completed actions.

## 5. Functional requirements

The following are proposed requirements. They are not all immediate implementation tasks.

**FR-01** AI service lifecycle The OS must eventually support starting, stopping, restarting, monitoring and updating AI services independently of the kernel.

**FR-02** Multiple runtimes and providers The architecture must allow multiple model runtimes and providers to coexist.

**FR-03** Local and remote execution The platform should support local inference, remote inference and hybrid workflows, subject to hardware capability and user policy.

**FR-04** Agent identity Every agent process must have a distinct, verifiable identity, separate from the human user’s identity and from other agents.

**FR-05** Scoped permissions An agent must receive explicit, limited permissions for files, applications, tools, network destinations and system operations.

**FR-06** Consent and approvals The OS must support approval requirements for sensitive or consequential operations. Policies may allow low-risk actions to proceed without repeated prompts.

**FR-07** Tool registry Applications and system services should be able to publish discoverable, versioned capabilities with clear permission requirements.

**FR-08** Task management Users should be able to inspect active tasks, progress, resource use, pending approvals and recent actions.

**FR-09** Cancellation Users and supervising services must be able to cancel tasks. Cancellation behavior and cleanup guarantees must be documented.

**FR-10** Context access Agents may access context only through approved services and scopes. Context sources and freshness should be identifiable.

**FR-11** Persistent memory controls If persistent agent memory is provided, users must be able to inspect, correct, export and delete it. Retention and synchronization policies must be explicit.

**FR-12** Audit history Security-relevant actions and tool use must generate structured audit records, subject to privacy and storage policies.

**FR-13** Resource controls Administrators and users must be able to constrain AI workloads by CPU, memory, accelerator use, storage, network and execution time where supported.

**FR-14** Application integration Applications should be able to expose selected operations through documented APIs without granting agents unrestricted access to their internal state.

**FR-15** Degraded operation AI service failure must not prevent login, desktop use, file access, system recovery or ordinary application execution.

**FR-16** Updates and trust AI runtimes, tools and integrations must have authenticated update and installation paths, integrity checks and rollback/recovery plans.

**FR-17** Accessibility The platform should allow AI services to assist with accessibility workflows under user control.

**FR-18** Explainable action records For every tool-mediated action, the system should record the requesting agent, the capability invoked, the target, the result and whether user approval was required or obtained.

## 6. Security, privacy and trust model

Security must be designed before agent autonomy is introduced.

### 6.1 Trust boundaries

At minimum, distinguish:

- Kernel and trusted core OS.
- Privileged system services.
- Human user processes.
- AI runtime and orchestration services.
- Individual AI agents.
- Third-party tools and plugins.
- Local models and inference engines.
- Remote model providers and external services.

Do not assume that a model’s output is trustworthy. Treat model output, retrieved content, documents, web pages and tool results as untrusted input unless independently validated.

### 6.2 Permission model

A future permission system should support:

- Identity-bound permissions.
- Per-resource and per-operation scopes.
- Read versus write distinctions.
- Explicit network access policies.
- Expiring or task-scoped grants.
- User-visible approval and revocation.
- Deny-by-default behavior for sensitive capabilities.

Avoid broad permissions such as “full computer access” as the default. If such a mode is ever offered, it must be clearly identified as high risk and require deliberate user action.

**Giving an agent one folder (G5 groundwork, G8 to expose).** The file
system part of "this agent may use this folder and nothing else" exists
in the kernel since G5 and is **not reachable from programs yet**:
`vfs_open_beneath(base, path, flags, &out)` and `vfs_stat_beneath`
resolve `path` relative to an open folder and refuse, with -EXDEV,
anything that would leave it - an absolute path, a ".." above the folder,
an absolute link, a link whose target leads out, a mount point (another
file system) on the way. These are the semantics of Linux's `openat2(2)`
with RESOLVE_BENEATH | RESOLVE_NO_XDEV, the model chosen; RESOLVE_IN_ROOT
(reading "/" in a link as the folder) was not, because a link meant for
the whole system would then silently name a different file inside. A
rename racing the lookup cannot make it escape: the final step runs on
the resolved text under the file system's lock, after checking under the
same lock that the folder is still the folder the handle was opened on
(otherwise -ESTALE). The usual owner and mode checks still apply on top.

What G8 built instead (docs/AGENTS.md section 2.1): a FOLDER GRANT given
to an agent, checked on the PLACE the VFS resolved for every operation
(the file system and the path inside it, links followed and ".." taken,
binds seen through), not on a handle the program passes. The planned
handle would have confined only the calls made "relative to" it; the
place check confines every path call an agent's program makes, with no
call to forget, and keeps the same semantics: another file system
(a mount) is outside, a link leading out is outside, a rename racing the
lookup leaves the operation on the place that was checked (the check
runs under the file system's lock). Rights (read, read-write), expiry,
revocation that closes open files, and an action record for every
refusal came in the same step. `vfs_open_beneath` itself stays
kernel-internal.

### 6.3 Prompt injection and malicious content

Documents, web pages, emails, source code and tool outputs can contain instructions intended to manipulate an agent. The architecture must not treat retrieved content as trusted policy.

Mitigations should include:

- Separation of system policy from untrusted content.
- Tool-level authorization independent of model instructions.
- Confirmation for sensitive actions.
- Output validation and argument checking.
- Restricted execution environments.
- Audit trails and incident investigation support.

### 6.4 Secrets and credentials

Credentials must be stored in a dedicated secure service. Agents should receive narrowly scoped, short-lived access where possible. Secrets must not be inserted into prompts or ordinary logs unnecessarily.

### 6.5 Privacy and data retention

For every data category, define:

- Where it is stored.
- Who owns it.
- Which processes can access it.
- Whether it can leave the device.
- How long it is retained.
- How it can be inspected, exported and deleted.

Remote inference must be visible and governed by user or administrator policy.

## 7. Resource management and hardware

AI workloads can be resource-intensive and can affect battery life, thermal behavior and responsiveness. They must be managed as ordinary but potentially high-cost workloads.

Requirements and design considerations:

- Account CPU time, memory, storage, network and accelerator usage per process or task.
- Support priorities that protect interactive desktop responsiveness.
- Provide cancellation and limits for runaway tasks.
- Avoid unbounded background inference.
- Respect battery saver, thermal limits and power profiles.
- Support graceful fallback when an accelerator is unavailable.
- Do not require a GPU or NPU for basic AI integration.
- Keep hardware-specific acceleration behind stable interfaces.

Hardware support should be capability-based. The runtime should discover what a device can actually do rather than assume that a model or accelerator is present.

Potential accelerator targets may include CPUs, GPUs and NPUs, but no particular vendor or device should be mandatory.

## 8. Reliability and recovery

The AI environment must be optional to the core OS and recoverable independently.

Requirements:

- AI services must be restartable without rebooting the OS.
- A failed agent must not corrupt another agent’s state.
- Tasks should have timeouts, cancellation and cleanup behavior.
- Long-running operations should persist enough task state to report interruption safely.
- Updates should support rollback.
- Corrupt or incompatible models should fail without destabilizing the system.
- Recovery mode must remain usable without AI services.
- The system must not block shutdown indefinitely waiting for an agent.

No AI component should be placed on a critical boot or login path unless a future, separately justified design proves it is necessary. The default design is that AI starts after the core system is operational.

## 9. Performance and user experience

The AI layer must not make Kovalen feel slower or less predictable.

Design targets to define during implementation:

- No mandatory AI startup delay during boot or login.
- Bounded resource consumption for background agents.
- Responsive cancellation and pause controls.
- Clear feedback for long-running tasks.
- No hidden network transfers.
- No unexplained background inference.
- AI services must yield to critical OS and interactive workloads.
- Users must be able to disable AI services without losing normal OS functionality.

Performance targets should be measured on a defined hardware test matrix. Do not invent universal thresholds before representative hardware and workloads are known.

## 10. Development roadmap

This roadmap deliberately separates architectural preparation from implementation. It does not authorize immediate coding.

### Stage 0 - Record the vision and constraints

Status: Planning document.

Deliverables:

- This architecture vision and requirements document.
- Agreement that AI is a planned first-class user-space workload.
- Agreement that the OS remains useful without AI.
- Agreement that security, privacy and user control are non-negotiable.

Exit criteria:

- The project owner approves or revises the principles.
- Conflicts with existing Kovalen design decisions are recorded.

### Stage 1 - Architecture impact assessment

Timing: When the core OS architecture is sufficiently stable for review.

Review existing and planned:

- Process and thread model.
- User/kernel privilege separation.
- IPC.
- Filesystem permissions.
- Service lifecycle.
- Networking.
- Credential handling.
- Logging and auditing.
- Resource accounting and scheduling.
- Driver and accelerator interfaces.

Deliverable: An architecture gap analysis identifying which existing interfaces already satisfy future needs, which need extension, and which should remain unchanged.

Exit criteria: Every proposed AI requirement has an identified OS dependency or an explicit decision to defer it.

#### Stage 1 progress (begun December 2026, with the gardening pass)

The owner chose to start Stage 1 during the gardening pass (PLAN.md
G1-G12): each folder's pass records here what its area already gives
the requirements above, what it lacks, and what was built. What is built
is a general OS facility - nothing in the kernel knows about AI (P3, P4,
section 11).

| Requirement | Area | Status | Notes |
|---|---|---|---|
| FR-13 resource controls, P8, section 7 | Memory (G1) | **Implemented, tested** | Resource groups (`src/sched/rgroup.h`): a memory limit over all a group's processes, checked in one atomic step where memory is promised (`user_memory_commit`); over it a request gets -ENOMEM, the rest of the machine doesn't feel it. Per-process limits stay as they were |
| FR-13, P8, section 7 (battery, heat, responsiveness) | Scheduler (G2) | **Implemented, tested** | A resource group's CPU cap: at most N permille of all processors per 100 ms period (what a period runs past its share, up to a tick per processor, is taken from the next: K387); members wait in user mode's doorway, never inside the kernel. A low-priority job can no longer keep every processor busy on an otherwise idle machine. Priorities (4 levels, stride shares) protect interactive work as before |
| FR-08 task inspection, P6 | Scheduler, memory (G2, G1) | Partly | Per process: CPU time, memory pages, file and network bytes (K14). Per resource group: CPU time, promised pages, members, capped periods, and (G5) disk bytes read and written (`rgroup_get_stats`; reads when the data comes from the disk for a member, writes when a member hands data to the disk layer - not at the cache's later writeback, which belongs to no process). Programs read a group's numbers with PROCESS_RGROUP_STATS (G4); the Task Manager view comes with the toolkit |
| FR-09 cancellation | Processes (G4) | **Implemented, tested** | Signals, `process_end` (polite stop, then kill), service groups signalled whole; a throttled member can be killed at once. G4: a whole task stopped in one call - PROCESS_RGROUP_KILL ends every process of a resource group the caller may signal, whatever started what |
| FR-13 resource controls, for programs | Processes (G4) | **Implemented, tested** | PROCESS_RGROUP_CREATE / _LIMITS / _STATS / _SPAWN / _KILL (abi/process.h): any program may make a group (limits only restrict), start programs in it (children stay in it) and read its numbers; a handle, transferable like any other |
| FR-13 energy budgets, section 7 (battery) | Drivers (G6, the power kit) | **Basis implemented, tested** | Each resource group now counts an ESTIMATE of the processor package's energy its members used (`rgroup.energy_uj`, `rgroup_get_stats`): once a second the RAPL package energy is shared out by CPU time (`process_energy_round`), and a round conserves it (programs + kernel + unattributed = the package's). It leaves out the screen, Wi-Fi and disks and is labelled an estimate (docs/POWER.md). An energy budget for a group of agent processes can be built on it, as the CPU cap was on CPU time. Not exposed to programs yet: PROCESS_RGROUP_STATS is in the frozen app interface v1 |
| FR-01 service lifecycle, FR-15 degraded operation | Services (G10) | Exists | initk starts, restarts and gives up on services; a service ending does not stop the system |
| FR-04 agent identity | Security (G8) | **Implemented, tested** | An agent is a kernel principal separate from accounts (docs/AGENTS.md): an entry in a registry (name, owner, created, state), its id in every program started as it (`struct cred.agent`) and in everything those start - no call drops, changes or forges it; it runs with its owner's account (never root's). Root makes agents for anyone, a person for themselves; an agent for no one. Agents last the boot (debt) |
| FR-05 scoped permissions (files, network) | Security, files, network (G8) | **Implemented, tested** | Default nothing; explicit, revocable, optionally timed grants: a folder (read or read-write), judged on the place the VFS resolved (one file system; `..`, links, binds, mounts can't lead out); network destinations, through the firewall (root's rules may name an agent, `agent NAME`; its own grants otherwise; no grant, no socket). A gate refuses every system call outside an agent's lot (screen, input, clipboard, services, disks, sessions...). Taken back: at once, and its open files and sockets no grant covers are closed. Tools: later (debt) |
| FR-08 task inspection, FR-09 cancellation (agents) | Security (G8) | **Implemented, tested** | `agents` / `AGENT_LIST`, `AGENT_GRANTS`: every agent the caller may see, its state, programs, grants with their use counts, records - also as versioned lines (`agents report`). Pause (its programs held, new ones start held), resume, stop (SIGKILL to all), remove - by root or its owner, never by an agent |
| FR-12 audit, FR-18 action records | Security (G8) | **Implemented, tested** | Typed records (seq, time, agent, account, program, kind, right, target, result, approval - "none" until the toolkit's dialogs) in a ring per agent and an append-only file per agent in the security store (`agent-UID-NAME.log`): every refusal of a grant, every change. One agent's flood fills only its own (the quota per principal). Security reports have a budget per account and their own ring and file; every store log keeps 4 old copies |
| FR-13 storage controls, FR-08 inspection | Block layer (G5) | Partly | A group's disk traffic is counted (PROCESS_RGROUP_STATS: disk_read_bytes, disk_written_bytes, as Linux's read_bytes/write_bytes), so a task's storage use can be inspected per group. No storage limit or throttle yet: the counters are what one would be built on |
| Section 7 (large model files), section 9 | Block layer (G5) | Measured | The block bench's `model_load_1m` reads 256 MiB in 1 MiB calls, as a model file is streamed: ~190 MiB/s under QEMU on a RAM disk, read-ahead combining 16 commands per MiB. The Legion's NVMe numbers and K376-K379 decide what to tune |
| FR-11 memory controls (deleting for good) | Encrypted volumes (G5) | Basis exists | An encrypted volume is erased for good by destroying its key (the header's slots): no overwriting of the data needed. A per-agent or per-store encrypted volume would make "delete this memory" final; the volume layer is ready, the policy comes with Stage 4 |
| FR-05 scoped permissions, FR-10 context access (one folder) | Files (G5) | **VFS part implemented, tested; not exposed yet** | Confined lookups (`vfs_open_beneath`, `vfs_stat_beneath`, fs/vfs.c): a path is resolved beneath an open folder and anything that would leave it is refused - "..", absolute paths and links, links leading out, mount points - also against renames racing the lookup (section 6.2). Kernel-internal: the system call and the rights come with G8 |
| FR-10 context access, FR-11 memory controls | Files (G5), security (G8) | To assess in G8 | The system-owned file chooser (toolkit TK5) is the natural way to grant one file |
| Accelerators | Drivers (G6) | Deferred | No GPU or NPU driver; section 7 says none may be required |
| Section 8: AI never on the boot path; recovery without AI | Boot, kernel start (G3) | **Exists, strengthened** | The kernel's start is named stages with deadlines; storage and network devices are contained (a stuck controller costs its deadline, not the boot), and a release acts on a hung stage (the rescue console, or a report). The rescue console needs no service at all, so it stays usable whatever an AI service does. AI services start after login, through initk, like any other (G10 to keep it so) |
| Section 7: CPU as the baseline accelerator, capability discovery | Processor (G3) | **Exists** | The vector state of AVX, AVX2 and AVX-512 is saved per thread (XSAVE/XSAVEOPT, FXSAVE fallback), so inference code may use them; programs discover them with CPUID and XGETBV, both unprivileged - no new interface needed. Intel AMX (tile registers, 8 KiB more per thread, per-process permission) is deferred: the Legion's Comet Lake CPU has neither AMX nor AVX-512 |
| Section 7: battery, heat, power profiles | Processor power (G3) | **Exists** | Speed Shift profiles (SYS_POWER_POLICY) and idle states; a background job's power is bounded by its resource group's CPU cap (G2). Measuring the cost of AVX state on context switches is a Legion task (arch.fpu benchmark) |
| FR-05 scoped permissions (network) | Network (G7) | **Implemented, tested** | An installed app's app.conf says `network = yes` or `network = no`; the kernel reads the line from the folder the hash rule just checked and refuses a `no` app (and every program it starts, /bin's included) IP sockets and pings with -EACCES, logged once per process in the kernel and security logs. Without the line: allowed for now, logged once per app (owner, G7). Checked when the socket is made, never per packet (`src/net/netaccess.h`; docs/APPS-SDK.md section 2) |
| Section 9 "no hidden network transfers", FR-08 inspection | Network (G7) | **Implemented, tested** | The connection log: every program's sockets - protocol, both ends, bytes each way, start and end, program and app - the last 256 that ended and those open (`NET_CONN_LOG`, `net log`; `src/net/netlog.h`). An unconnected UDP socket shows each peer apart, with its own bytes and datagrams, up to 64 a socket and the rest together (`NET_CONN_LOG2`, K409). Root sees all accounts', others their own. Nothing per packet: the counts are the sockets' own |
| FR-08, an assistant reading the machine | Network (G7) | **Implemented, tested** | One versioned record of the network (`NET_REPORT`, `net status`): each adapter's link, address, gateway, lease and counters, DNS, Wi-Fi's state, signal and network (the name for root and the person logged in), the firewall's drops, the scan and flood guard's counters (version 2, K417), the off switch, apps refused or undeclared. Fields are only ever added at the end |
| P5 offline first | Network (G7) | **Implemented, tested** | The network-off switch (`NET_OFF`, `net off`/`net on`, root): every adapter's gate shut, DHCP addresses given up, Wi-Fi's radio held off (its saved switch unchanged), connections to other machines reset, routing refuses all but this machine; loopback keeps working. The desktop and every app package pass their self-tests with the network off (`app_packages_and_the_desktop_work_with_the_network_off`). Kept across a restart (K409): root's `Settings/network-switch`, saved safely, read with the firewall's file; damaged means off. Until it is read at boot the network is on, as the firewall's rules are not in force yet either |
| FR-05 scoped permissions (where an app may go), FR-04 (a subject for agents) | Firewall (G7b) | **Implemented, tested** | Firewall rules name a SUBJECT: any program, or an installed app by the identity the hash rule checked (`process->net_app`), so a program can't claim one; NET_FW_SUBJECT_AGENT is reserved for agents' identities (refused with -ENOSYS until they exist). An app with outgoing allow rules gets only those (hosts, networks, ports, per profile), checked at connect and at a datagram to an address, never per packet; `strict` makes every app need one. Root only, no app or agent path to change a rule (`src/net/firewall.h`) |
| FR-12/18 audit, P6 transparency | Firewall (G7b) | **Implemented, tested** | Every rule change, option, Home network, profile change and refusal of an app is a structured security-log record (who, what, which rule, result); packet-driven ones summed up per rule every 10 s or rate-limited. `NET_FW_EXPLAIN` / `firewall explain` says which rule decides a packet or a connection and why, in which profile (each adapter's own since K422, and the explanation names the adapter); `NET_FW_REPORT` is the firewall as one versioned record (each adapter's profile and network since version 2, rules with hits and last use, counters) - for people and agents alike |
| Section 7: battery (the network) | Network (G7) | **Implemented, measured on QEMU** | The `net` thread sleeps to its next deadline: 90 -> 1 wake-ups a second idle (QEMU's e1000, `net.power`; the Legion's idle 91 came from polling `wlan0`); the `inet` thread 1 -> 0 (docs/POWER.md). To be confirmed on the Legion with `power report` |
| FR-13 resource controls (network), P8 | Network (G7b) | **Implemented, tested** | Each app's network use: bytes in and out to other machines and over loopback, summed over all the app's processes for the boot, counted where the sockets count theirs (one branch and an add per piece, `src/net/netlog.h`). Root may cap an app in bytes per hour (`NET_APP_CAP`, `net cap APP SIZE`); over it the app's sends fail with -EDQUOT until the hour starts over, receives are never dropped, loopback is never capped (a local model server stays reachable). Read with `NET_APP_USAGE` / `net apps` (root and the person logged in). Caps are kept across a restart in firewall.conf with the firewall's settings (K412) |
| FR-12/FR-18 audit, P6 explainability (the network) | Network (G7b) | **Implemented, tested** | The firewall's scan and flood guard (`src/net/fwguard.h`) blocks a source that probes many closed ports or floods new connections, for a time that doubles with each repeat (1 min to 1 h); every block start, every lifted block and every cap reached or set is a structured security event (rate-limited: 10 blocks a minute, the rest counted and said). Blocks are readable by a program (`NET_GUARD_LIST`: who, why, since when, time left; `NET_GUARD_STATUS`), so an agent can explain why a machine can't connect; `fwguard_blocked()` is what `firewall explain` asks. Root lifts a block (`NET_GUARD_UNBLOCK`, `net unblock`). Root alone switches the guard off or allow-lists a network that scans on purpose (`NET_GUARD_SET`, `firewall guard`, K413; kept in firewall.conf, audited); an agent's program never may, root or not, and is refused with a record that says so. `NET_GUARD_STATUS` version 3 says whether the guard is on and lists the allow-list |
| FR-12/FR-18 audit (tamper-evident records), P6 | Library, security (G8c) | **Implemented, tested** | Every line of the security store's logs (security.log, reports.log, each agent's action records) carries a running SHA-256 link to the line before, across rotation (`src/lib/log_chain.h`). `security verify` checks every log from its oldest copy and names the first broken link (an edited, removed or inserted line, or a removed copy), with `--report` as versioned lines. A power cut's half line is attested by the next write and reported as such, not as tampering. Within a start the kernel keeps each log's chain end (K439) and `security verify` compares, so lines cut off, links recomputed or a copy deleted in this start are caught. Honest limit: no secret key across starts - someone who changes the disk while Kovalen is not running, recomputing every link after an edit or cutting lines off the end, is not caught (PLAN.md K439: a TPM-sealed key) |
| FR-08 inspection, P6 (the kernel log), section 3.1 machine-readable state | Library (G8c) | **Implemented, tested** | The kernel log as records (`HWINFO_LOG_ENTRIES`, abi/hwinfo.h; root only): a sequence number per message (a gap is a message not kept, never a silent loss), time, level, the source ("Wi-Fi", "files[12] uid 1000") and the text as fields, read on from a sequence. The text stream (`HWINFO_LOG`, the kept log on disk) is unchanged |
| Section 3.1 clear refusals, an agent explaining an error | Library (G8c) | **Implemented, tested** | `error_explain()` next to `error_name()` (lib/errno.h, in the kernel and every program): one plain sentence per error code saying what happened and what usually helps; the host check fails when a code in abi/errno.h has none |
| Section 6 (secrets), P3 | Library (G8c) | **Implemented, tested** | AES's software path (no AES-NI) is constant-time for AES-256 too - the disk encryption's - with the S-box computed, never looked up; the random generator's hash wipes its working state (the pool holds key material) |
| Section 3.1 the person keeps a real view and a real hand (high contrast) | Toolkit (TK9) | **Implemented, tested** | "High contrast black" (docs/TOOLKIT.md "Built in 1.5"): every kui window and the desktop. It is the person's alone: the High contrast switch in Settings > Accessibility is person-only (`KUI_PERSON_ONLY`; the owner, 23 December 2026), so an agent can't turn it off and leave someone unable to see what it does next (text size, reduced motion and the focus ring stay open to agents); the state is machine-readable (` contrast=high` on the meaning tree's first line), so an agent knows how the person sees the screen |
| Section 3.1 the person in control (Settings upgrade, 29 December 2026) | Settings, desktop, kernel | **Implemented, tested** | Default apps, Trash (Empty Trash, auto-delete), Clipboard, the per-app notification switches and the Kovalen name are person-only (`KUI_PERSON_ONLY`): an agent can't choose which program opens the person's files, delete the Trash, read or replay the clipboard history (the kernel's agent gate also refuses `SYS_CLIPBOARD_HISTORY`, and the items are drawn, in no meaning tree), or silence the app that would tell the person what it does. Audit 17 (1 January 2027) added Do Not Disturb and the Pop-ups card (they silence every app at once), the keyboard layout (another one makes the person's password wrong at the lock screen), the mouse's Pointer card (left-handed or a crawling pointer takes the pointer away), what the lid does, and the desktop layout with the panel's list and the launcher's Pinned switch (as the panel's own page): each `KUI_PERSON_ONLY`, refused again in the page's update (`app_refuse_agent`), readable in the meaning tree. A change that could not be saved is dropped, not shown nor written later (`settings_discard`), and a system choice writes only the key that changed Honest state: a blocked notification is counted, never dropped without a trace (the `notifyrecord` domain); a sender is named by the subject the kernel checked (`STATS_SUBJECT`), not by its file's name; "Installed" says "Not recorded" rather than guess |
| Section 3.1 honest machine-readable state (Files) | Files (K551) | **Implemented, tested** | `files --json` gives what Files shows without its window, versioned (keys only added within version 1): a folder; the Trash, each item with the path it came from (what Restore uses; null when its note is damaged); the Starred and Recent lists with full paths; and a search of a tree (any case, real folders only, depth and folder limits, with "searched", "unreadable" and "truncated" said, never a silent cut). A shortcut has `"kind": "shortcut"`, its `target` and `target_kind` (`missing` when broken: never shown as a plain file). Reads only; the kernel decides what may be read |

Still to do for resource groups: initk service files naming a group's
limits (G10); the Task Manager showing groups (with the toolkit).
PLAN.md tracks them (K366).

### Stage 2 - Define stable OS contracts

Timing: After the gap analysis, before implementing an AI runtime.

Specify:

- Process identity and capability contracts.
- Secure IPC contracts.
- Service lifecycle contracts.
- Resource limit and accounting interfaces.
- Filesystem and document access contracts.
- Credential service contract.
- Audit event format.
- Application capability publication format.

Deliverable: Versioned interface specifications and security review.

Exit criteria: The contracts are sufficiently precise to support independent implementations and testing.

### Stage 3 - Security and threat model

Timing: Before enabling agents to execute tools.

Specify:

- Trust boundaries.
- Agent identity.
- Permission grants and revocation.
- Approval policies.
- Sandboxing.
- Prompt-injection threat handling.
- Secrets handling.
- Audit and incident response.
- Update and rollback trust.

Deliverable: Threat model, abuse cases, permission matrix and security test plan.

Exit criteria: High-risk operations have enforceable controls that do not depend solely on model cooperation.

### Stage 4 - AI runtime design

Timing: After the OS contracts and security model are approved.

Design:

- Runtime service architecture.
- Model adapter interface.
- Agent lifecycle.
- Task state and cancellation.
- Tool registry and broker.
- Local and remote inference.
- Context access.
- Resource accounting.
- Failure handling.

Deliverable: Detailed user-space runtime specification.

Exit criteria: The design supports multiple providers and agents without requiring kernel modifications for ordinary model or tool changes.

### Stage 5 - Minimal controlled prototype

Timing: Only when core Kovalen priorities permit.

Suggested initial scope:

- One user-space AI runtime.
- One local or remote model adapter.
- One restricted agent.
- One read-only tool.
- Explicit permission grant.
- Visible activity and audit record.
- Reliable cancellation.
- No automatic destructive actions.

Exit criteria: The prototype works without destabilizing the OS, respects permissions and can be disabled completely.

### Stage 6 - Bounded actions and application integration

Add, incrementally:

- Read-only application capabilities.
- User-approved document creation and editing.
- Reversible file operations.
- Developer-tool integration.
- Task history and recovery.
- More than one agent with separate identities.

Each capability must have its own tests and permission definition.

### Stage 7 - Mature human–AI environment

Only after earlier stages are stable:

- Shared workspaces.
- Multi-agent coordination.
- Advanced local inference.
- Optional remote/hybrid workflows.
- Fine-grained resource scheduling.
- Organization policies.
- Expanded application ecosystem.

This stage is intentionally open-ended. It should be driven by real user needs and validated technology, not by assumptions about future AI capabilities.

## 11. Dependencies on the existing Kovalen project

The AI environment depends on a mature OS foundation. It should not distract from current kernel and platform priorities.

Important dependencies include:

- Reliable process and thread management.
- Stable user-mode execution.
- Memory isolation and robust virtual memory.
- Secure IPC.
- Filesystem correctness and permission enforcement.
- Networking and credential protection.
- Service supervision and recovery.
- Scheduling and resource accounting.
- Stable device and accelerator interfaces.
- Logging, diagnostics and system update mechanisms.

Not every AI feature requires every dependency to be complete. However, any feature must be limited to the guarantees that the current OS can actually provide.

The AI runtime should initially be a normal user-space service. Avoid adding AI-specific complexity to the kernel unless a demonstrated OS-level requirement cannot be satisfied through existing abstractions.

## 12. Non-goals and decisions to defer

The following are explicitly out of scope for the initial architecture work:

- Building an AI model.
- Training foundation models.
- Choosing a permanent model vendor.
- Building a general autonomous agent with unrestricted access.
- Making AI mandatory for login, desktop or system recovery.
- Adding speculative kernel AI instructions or model-specific kernel code.
- Promising support for every GPU, NPU or inference engine.
- Defining a complete multi-agent economy or social network.
- Implementing all proposed features immediately.

Decisions to defer until evidence exists:

- Exact model formats and inference engines.
- Exact agent communication protocol.
- Whether context storage is centralized or divided among services.
- Exact sandbox technology.
- Exact accelerator abstraction.
- Exact user-interface design.
- Exact resource quotas and performance targets.

These decisions should be made against real Kovalen capabilities, security testing and representative hardware.

## 13. Risks and mitigations

Risk: AI scope distracts from core OS completion. Mitigation: Keep this document as an architectural constraint and defer implementation until dependencies are ready.

Risk: A privileged AI service becomes a security vulnerability. Mitigation: Keep agents in user space, isolate them, minimize privileges and mediate tools.

Risk: Model output is incorrect or manipulated. Mitigation: Treat model output as untrusted; validate tool arguments and enforce authorization outside the model.

Risk: AI consumes excessive battery or system resources. Mitigation: Add per-process accounting, limits, priorities, cancellation and power-aware scheduling.

Risk: Vendor lock-in. Mitigation: Use stable provider-neutral interfaces and replaceable adapters.

Risk: Persistent context exposes private information. Mitigation: Explicit ownership, visibility, retention controls, scoped access and deletion.

Risk: AI service failure affects the OS. Mitigation: Keep AI off critical boot paths and ensure independent service recovery.

Risk: Architecture is overdesigned for capabilities that do not materialize. Mitigation: Define interfaces around demonstrated OS needs, keep optional features modular, and review assumptions periodically.

## 14. Acceptance principles for future implementation

A future AI feature should not be accepted merely because a demonstration works.

At minimum, each feature should have:

- A written purpose and scope.
- Defined user and system permissions.
- A threat and failure analysis.
- Explicit resource limits or accounting.
- Unit and integration tests.
- Negative tests for unauthorized operations.
- Cancellation and recovery tests.
- Performance measurements on representative hardware.
- User-visible status and action history where appropriate.
- Documentation of limitations and known issues.

A feature must not be described as secure, supported or production-ready without evidence appropriate to that claim.

## 15. Open architecture questions

These questions should be answered during the relevant roadmap stages, not prematurely:

1. What process identity model can safely distinguish users, services and individual agents?

2. Should permissions be represented as capabilities, policy rules, or a combination?

3. How can an application publish tools without exposing dangerous internal operations?

4. How should the OS represent approval for actions that span multiple applications?

5. What is the safest way to provide an agent with temporary access to selected files?

6. How should context be partitioned between user-owned data, application data and agent-specific memory?

7. How can remote inference be made transparent and policy-controlled?

8. How should agent tasks survive service restarts without repeating non-idempotent actions?

9. How should resource scheduling balance interactive responsiveness against long-running inference?

10. What minimum hardware and OS capabilities are required for a useful local AI runtime?

## 16. Project governance and document maintenance

This document should evolve as Kovalen evolves.

Recommended rules:

- Keep this document in the Kovalen architecture documentation when the repository documentation structure is ready.
- Record major architectural decisions separately as Architecture Decision Records (ADRs).
- Each ADR should state the problem, options considered, decision, consequences and date.
- Revisit assumptions when the process model, security model, IPC or resource management changes.
- Do not silently turn a future requirement into an immediate coding task.
- Mark requirements as Proposed, Accepted, Implemented, Tested or Deferred.
- Record evidence for implementation and testing status.

Suggested requirement status meanings: Proposed: Identified but not approved. Accepted: Approved as a design requirement. Implemented: Code exists. Tested: Defined tests passed. Validated: Tested in the intended environment with documented evidence. Deferred: Deliberately postponed.

## 17. Final direction

Kovalen should be built as a dependable operating system first, with architecture that deliberately leaves room for secure and capable human–AI collaboration.

The human remains in control. AI systems receive useful capabilities, not unlimited authority. Both use common OS services, but their identities, permissions and responsibilities remain clear.

The platform should be open to different models and implementations, resilient without AI, respectful of privacy, efficient with hardware and transparent about actions.

The immediate task is not to build the AI environment. It is to preserve the architectural options and identify the dependencies so that future implementation is natural rather than a collection of patches.

Long-term principle:

> Build an operating system where humans and AI can work together through a common, secure and reliable platform — without making either one dependent on blind trust in the other.

END OF DOCUMENT
