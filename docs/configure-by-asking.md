# Configure Nubols by asking

Configurer is a built-in profile for setup work. It has opt-in configuration tools that ordinary profiles do not carry. No source checkout is required: the binary bundles documentation and installation metadata.

## Describe the outcome

Switch with `/agent configurer`, or launch `nubols --configurer`. Then ask:

> Create a project-local reviewer that can read and search files but cannot run commands or edit. Keep my current model.

Configurer should clarify missing purpose, scope, permissions and triggers before writing. It should not choose a model just because a documentation example uses one.

## Inspect, change, verify

1. **Inspect:** resolve effective settings, winning files, capabilities, diagnostics, executable paths and versions.
2. **Clarify:** resolve missing requirements, such as global versus project scope or which session receives an event.
3. **Change:** use typed configuration changes for supported settings and file tools for capability documents.
4. **Verify:** inspect again and explain the effective result and when it applies.

For the reviewer example, expect a project agent file containing reading tools and no explicit `model` field. Select `/agent reviewer` and try a read-only task.

## Useful requests

- “Why is this model selected? Show which setting wins.”
- “Which skills are available, selected, and loaded?”
- “Set up a file-watch hook; ask me about routing and permissions first.”
- “Turn full conversation screen off and verify the saved preference.”

Available, selected and loaded are different states. A skill appearing in the catalog does not mean its full body is in context. MCP connections and tools are also resolved lazily.

## When changes apply

Settings affect subsequent requests; active turns retain their snapshots. Definitions refresh on inspection or later access. Hook sources reconcile without restarting, but HTTP bind and port remain startup settings.

The default model, reasoning effort and security mode are fields of the Default agent (`agents/default.md`), not `config.json`; Configurer changes them there.

Switching profiles can remove Configurer's tools. Its handoff result includes the resulting profile. Return to `/agent configurer` to inspect again; `/agent default` restores Default.

## Boundaries

Configurer makes persistent changes, not just suggestions. Sandbox restrictions still apply: a project-confined session cannot freely write global configuration outside its boundary.

The typed tool accepts supported settings only. Other documents use file tools and validation. See [agent profiles](agents.md#configurer--inspect-change-verify) for detailed fields.
