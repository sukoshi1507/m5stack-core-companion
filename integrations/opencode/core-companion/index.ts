// OpenCode V2 local plugin: pushes cards to the Core Companion bridge.
//
// Install: copy this directory to ~/.config/opencode/plugins/core-companion/
// (or .opencode/plugins/core-companion/ in a project) and keep the companion
// bridge running. The plugin registers a `companion_notify` tool and never
// throws into OpenCode if the bridge is offline.
//
// Requires:
//   POST http://127.0.0.1:8765/notify
//   { source, title, body, level }

import { Plugin } from "@opencode/plugin"

const DEFAULT_ENDPOINT = "http://127.0.0.1:8765"

async function pushCard(endpoint, payload) {
  try {
    const response = await fetch(`${endpoint}/notify`, {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify(payload),
      signal: AbortSignal.timeout(1500),
    })
    if (!response.ok) return { ok: false, error: `HTTP ${response.status}` }
    const data = await response.json().catch(() => ({}))
    return { ok: true, id: data.id }
  } catch (error) {
    return { ok: false, error: String(error) }
  }
}

export default Plugin.define({
  id: "core-companion",
  async setup(ctx) {
    const endpoint = String(ctx.options?.endpoint ?? DEFAULT_ENDPOINT).replace(/\/+$/, "")

    await ctx.tool.transform((editor) => {
      editor.namespace({
        name: "companion",
        description: "Affiche une carte sur l'ecran du compagnon USB M5Stack.",
      })
      editor.add({
        name: "notify",
        description:
          "Affiche un message sur l'ecran du petit compagnon M5Stack (titre, corps, niveau). A utiliser pour signaler une etape, un resultat ou une question.",
        input: {
          type: "object",
          properties: {
            title: { type: "string", description: "Titre court (40 caracteres max)" },
            body: { type: "string", description: "Corps du message (environ 5 lignes de 46 caracteres)" },
            level: {
              type: "string",
              enum: ["info", "ok", "warn", "error"],
              description: "Couleur/statut de la carte",
            },
            subtitle: { type: "string", description: "Sous-titre optionnel" },
            ttl: { type: "number", description: "Duree d'affichage en secondes (defaut 900)" },
          },
          required: ["title"],
          additionalProperties: false,
        },
        execute: async (input) => {
          const result = await pushCard(endpoint, {
            source: "opencode",
            title: input.title,
            body: input.body ?? "",
            subtitle: input.subtitle ?? "OpenCode",
            level: input.level ?? "info",
            ttl: input.ttl ?? 900,
          })
          if (!result.ok) {
            return { content: `Compagnon injoignable (${result.error}). Le message n'a pas ete affiche.` }
          }
          return { content: `Message affiche sur le compagnon : ${input.title}` }
        },
      })
    })
  },
})
