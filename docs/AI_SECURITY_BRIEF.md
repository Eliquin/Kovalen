# AI-aware security and permissions: the owner's brief

This file holds the owner's engineering brief for the stage after the audit
(PLAN.md K1161), word for word as given on 30 December 2026, followed by the
changes agreed with the owner the same day. The brief decides the goals and
the deliverables. The changes decide where it meets what Kovalen already
has. Where the two differ, the agreed changes win.

The stage comes after the audit of every folder (docs/audit/MASTER_AUDIT.md,
folders 13-20). It joins the per-app permissions (K998) and Human Only
(K847-K850, docs/AGENTS.md 2.7). The local test agent, Qwen3-0.6B (K1160),
comes after it and tests the result.

## Agreed changes (owner, 30 December 2026)

1. **Much of it already exists.** Built since G8 (docs/AGENTS.md):
   - agents are their own principals, an identity set by the kernel, never
     by a program's name; agents never inherit the person's rights, and an
     agent's child programs stay agents;
   - an agent can make, start or change no agent;
   - explicit grants: folders read or write, timed, revocable, with
     revocation rechecked at every use;
   - what comes in to an agent is bound to its grants, and handles passed
     to it come from an allow-list of kinds;
   - action records, the person's yes for anything destructive, and pause
     and stop (Ctrl+Alt+Pause).

   So Phases 1-2, and much of 5 and 7, are an audit of what is there plus
   the gaps it finds, not new design.
2. **Listings.** Human Only refuses at the kernel's authorization check, and
   the kernel also leaves marked names out of an agent's listings, because a
   name alone can leak ("layoff-list.docx"). The rule: not only hiding, and
   never done in the file manager.
3. **No per-file AI_READ/AI_WRITE bits.** The existing grant model (scoped
   capabilities per agent) plus one Human Only mark, which overrides every
   grant, covers the brief's examples (the coding agent, the diagnostic
   agent) without a second permission list on every file.
4. **Undeclared programs.** The biggest threat is a program that never says
   it is an agent. Human Only is built together with the per-app permissions
   (K998) and "only apps the person started" (K849): a marked item opens only
   in programs the person started, whatever they claim to be.
5. **Switching it is person-only.** Human Only On/Off happens only from the
   window in front, after the person's own press. Never from a settings
   file, a script or an agent, so malware can't simply switch it off.
6. **Leak channels to cover:** the clipboard; screen capture, Snip and the
   Magnifier; kui's meaning tree and window contents; notification text; the
   Search index and thumbnails; crash reports and logs that quote content;
   Transfers' checksum lists.
7. **When the mark goes on:** an agent's open handles and mappings to that
   item are revoked at once (the handle revocation pass). The person's own
   programs keep theirs.
8. **Where the mark lives:** on ext4. FAT and exFAT can't keep it, so
   copying a marked item onto one asks the person. NTFS stays read-only.
   Backups (keepfiles) and Transfers keep the mark.
9. **"Kernel restart"** (Phase 9) means instead: a reboot (the mark
   survives), a service restart (accountk, sessionk, portalk), and a power
   cut while the mark is being set.
10. **Documents.** The repo extends its documents rather than adding parallel
    ones:
    - identity, permissions, Human Only and delegation go in docs/AGENTS.md;
    - the threat model goes in PLAN.md section 5;
    - the test plan is the one new file, docs/AI_SECURITY_TESTING.md.

    This replaces the brief's five files (section 13).
11. **Order.** First the deliverables before code (section 15, "Initially
    provide") for the owner's approval. Then the build in stages, each with
    tests that fail without its fix and a fresh independent review, each
    stage ending on the Legion.

---

## The owner's brief, word for word

# Engineering Assignment: AI-Aware Security and Permission Architecture

## 1. Mission

Design an extension to Kovalen OS's security architecture that treats AI agents as first-class security principals.

Traditional operating-system permission models were designed primarily around human users, groups, processes and system services.

Modern operating systems must also account for autonomous AI agents that can:

- Read and modify files.
- Execute programs and scripts.
- Interact with system services.
- Access hardware and devices.
- Communicate with other processes.
- Delegate tasks to other agents.
- Make autonomous decisions and perform multi-step operations.

Kovalen must be designed for this reality.

The objective is to introduce a unified, kernel-enforced security framework that allows humans to collaborate with AI agents without surrendering control over their data, applications, hardware or operating system.

This is an architectural and security engineering task, not simply a new file-manager feature.

## 2. Core design principles

The architecture must follow these principles:

1. Human ownership and control must remain fundamental.
2. AI agents must have distinct, verifiable security identities.
3. AI agents must never automatically inherit the permissions of their human owners.
4. Every agent must operate with explicitly granted permissions.
5. Permissions must be enforceable by the kernel, not merely by applications or desktop interfaces.
6. An agent must never be able to grant itself additional authority.
7. Untrusted agents must be isolated from trusted agents and human resources.
8. Permissions must be revocable.
9. Delegated permissions must never exceed the original authority.
10. Security must remain effective even if an AI application is compromised or behaves maliciously.

The operating system must remain fully functional without any AI component installed.

## 3. Phase 1 — Audit existing Kovalen security architecture

Before proposing implementation changes, inspect the existing repository.

Pay particular attention to:

- `src/security`
- `src/proc`
- `src/mm`
- `src/fs`
- `src/abi`
- `src/sync`
- User-space filesystem and file-management applications.
- IPC and system-service mechanisms.
- Existing identity, permission and capability implementations.

Identify:

- Existing user and group identities.
- Current access-control mechanisms.
- File ownership and permission enforcement.
- Process identity and privilege management.
- Kernel/user-space security boundaries.
- Existing capability mechanisms.
- IPC authorization.
- Device-access authorization.
- Existing audit logging.
- Privilege escalation protections.

Do not assume that any proposed functionality is missing until the actual implementation has been inspected.

Produce an audit documenting what already exists, what can be extended and what genuinely needs to be implemented.

## 4. Phase 2 — Introduce AI security principals

Design a security identity for each AI agent.

An AI agent must have its own identity, independent of the human user who launched it.

Consider:

- Unique agent identifiers.
- Agent ownership.
- Agent trust classification.
- Agent execution identity.
- Agent permissions.
- Agent lifecycle.
- Agent termination and revocation.
- Agent-to-agent isolation.
- Agent authentication and identity verification.

Do not identify agents based exclusively on executable names, application names or self-reported metadata.

The kernel must have a trustworthy mechanism for establishing and verifying agent identities.

Consider how identities remain protected when an agent launches subprocesses, invokes helpers or delegates tasks.

## 5. Phase 3 — Extend the permission model

Design a unified permission model that supports both traditional users and AI agents.

Consider extending the existing access-control framework with independent AI permissions.

Potential permissions include:

- `AI_READ`
- `AI_WRITE`
- `AI_EXECUTE`
- `AI_DELETE`
- `AI_METADATA`
- `AI_SHARE`
- `AI_DELEGATE`

These are conceptual examples. Evaluate whether they fit the existing architecture or whether a more flexible capability-based model is appropriate.

The permission system must support:

- Human-only resources.
- AI read-only resources.
- AI read/write resources.
- AI execution permissions.
- AI metadata restrictions.
- AI delegation restrictions.
- Human approval requirements.
- Explicitly denied resources.
- Time-limited permissions.
- Task-scoped permissions.

Permissions must be independently configurable.

For example, a human owner may have full access to a document while every AI agent is denied access.

A coding agent may have permission to modify source code without being permitted to access personal documents or system credentials.

## 6. Phase 4 — Human-only protection

Implement the architectural foundation for a human-only resource policy.

The intended user experience is simple:

A human right-clicks a file, folder, document or application and selects:

`Human Only: ON / OFF`

However, the underlying implementation must be robust.

When enabled:

- AI agents cannot read the contents.
- AI agents cannot modify the resource.
- AI agents cannot delete or execute it.
- AI agents cannot bypass the restriction through alternative filesystem APIs.
- AI agents cannot access it through another process or service.
- AI agents cannot obtain its contents through IPC delegation.
- AI agents cannot bypass restrictions through symbolic links, hard links or alternate resource paths.
- AI agents cannot access protected metadata unless explicitly permitted.

Consider inherited policies for folders and their descendants.

Define how copying, moving, renaming, linking, backing up and restoring protected resources affect their policies.

The protection must be enforced at the kernel authorization boundary.

Do not rely on hiding files, filtering directory listings or modifying the file manager.

Also investigate how to handle already-open file descriptors, memory mappings, cached content and running processes when a resource becomes protected or permissions are revoked.

The security model must define these cases explicitly.

## 7. Phase 5 — Prevent delegation and indirect-access attacks

An agent must not be able to bypass its permissions by asking another process to perform an operation on its behalf.

Investigate:

- Subprocess creation.
- Helper processes.
- IPC requests.
- Service-mediated access.
- Agent-to-agent communication.
- Permission delegation.
- Shared memory.
- File descriptors and handles.
- Cached or indexed resource content.
- Process memory inspection.

Delegation must be explicit, auditable and bounded by the original authority.

A restricted agent must not be able to use a more privileged agent as a proxy to access prohibited resources.

Also consider compromised trusted agents and malicious third-party applications.

## 8. Phase 6 — Unified capability-based security

Evaluate whether Kovalen should extend its existing permission system with capability-based authorization.

The objective is to give each agent only the authority required for its assigned task.

For example:

A coding agent receives:
- Read access to designated source folders.
- Write access to its assigned working tree.
- Permission to execute approved build tools.
- Permission to read build logs.
- No access to human-only documents.
- No access to private credentials.
- No unrestricted system-administration privileges.

A diagnostic agent receives:
- Read access to approved system metrics.
- Read access to diagnostic events.
- Permission to inspect selected performance information.
- No unrestricted access to personal files.
- No permission to modify kernel code.

Evaluate capability creation, ownership, transfer, revocation, expiration and auditing.

Avoid creating a complex framework without a demonstrated need.

## 9. Phase 7 — Security against malicious agents

Investigate protections against:

- Privilege escalation.
- Identity spoofing.
- Permission forgery.
- Unauthorized delegation.
- Agent impersonation.
- Unauthorized process inspection.
- Unauthorized memory access.
- Filesystem bypasses.
- Credential theft.
- Unauthorized network access.
- Modification of security policies.
- Tampering with audit logs.
- Malicious or compromised plugins and tools.

Consider separate execution environments and resource limits for untrusted agents.

A trust classification must never be treated as a substitute for actual authorization checks.

## 10. Phase 8 — User-facing permission management

Design a clean, understandable interface.

The user should be able to inspect:

- Which AI agents exist.
- What each agent can access.
- Which permissions have been granted.
- Which permissions have been denied.
- Which resources are human-only.
- Which permissions are temporary.
- Which agents have delegated authority.
- Which operations were denied.

Provide simple resource-level controls without exposing unnecessary technical complexity.

Advanced users should also be able to inspect detailed security policies.

The interface must reflect the actual kernel-enforced policy, not maintain a separate permission database that can disagree with it.

## 11. Phase 9 — Security testing

Develop a comprehensive test plan.

Include:

- Human access to human-only resources.
- AI access to explicitly permitted resources.
- AI access to human-only resources.
- Attempts to bypass restrictions through alternative APIs.
- Symbolic and hard-link cases.
- Permission inheritance.
- Permission revocation.
- Existing open handles.
- Memory mappings.
- Subprocesses.
- IPC delegation.
- Agent impersonation.
- Privilege escalation.
- Multiple concurrent agents.
- Compromised-agent simulations.
- Kernel restart and recovery.
- Malformed permission requests.
- Security audit integrity.

Test both permitted and denied operations.

Security tests must demonstrate that restrictions are enforced at the actual authorization boundary.

Do not claim tests were executed unless they were actually executed.

## 12. Performance and reliability requirements

Security must not introduce unnecessary overhead.

Evaluate:

- Authorization-check cost.
- Permission-cache design.
- Capability lookup performance.
- Concurrent agent activity.
- Memory consumption.
- Lock contention.
- Filesystem throughput.
- Permission revocation overhead.

Prefer efficient, predictable mechanisms.

Avoid unnecessary allocations, duplicated permission databases and excessive kernel locking.

The system must fail securely if authorization information is unavailable or corrupted.

## 13. Documentation

Produce:

- `ai_security_architecture.md`
- `ai_permissions.md`
- `ai_identity_model.md`
- `ai_security_threat_model.md`
- `ai_security_testing.md`

Document the architecture, trust boundaries, permission semantics, enforcement points, attack scenarios, limitations and future extension possibilities.

## 14. Implementation constraints

- Preserve existing Kovalen architecture where practical.
- Extend existing security mechanisms instead of duplicating them.
- Do not introduce unnecessary abstractions.
- Do not leave permanent stubs or fake implementations.
- Do not weaken existing human security boundaries.
- Do not trust AI applications to enforce their own restrictions.
- Do not grant agents implicit human privileges.
- Do not compromise performance for unnecessary complexity.
- Keep AI functionality optional.
- Keep the OS usable without AI.
- Maintain compatibility with existing applications where possible.
- Separate architectural proposals from implemented functionality.

Do not immediately rewrite large portions of the kernel.

First produce the audit, threat model, architectural proposal, dependency map and staged implementation plan. Identify any changes that would require modifications to existing security primitives.

After approval, implement incrementally.

## 15. Expected deliverables

Initially provide:

1. Existing security architecture audit.
2. Identified security gaps.
3. Threat model.
4. Proposed AI identity architecture.
5. Proposed permission and capability model.
6. Human-only enforcement design.
7. Delegation and isolation design.
8. Required kernel and user-space changes.
9. Performance implications.
10. Staged implementation roadmap.
11. Security test plan.

After implementation, provide:

1. Exact files modified.
2. Implemented security mechanisms.
3. Actual enforcement points.
4. Tests executed and their results.
5. Performance measurements.
6. Known limitations.
7. Remaining security debt.

## Final architectural principle

Kovalen must support meaningful human–AI collaboration without requiring humans to surrender control over their own operating system or personal resources.

AI agents should be capable collaborators, not unrestricted administrators.

Human authority must remain explicit, enforceable and revocable.

Build a security architecture that can accommodate the AI ecosystem of today and the autonomous agents of tomorrow.
