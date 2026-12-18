// A narrow relay for model providers that don't accept requests from a
// browser. It forwards one chat-completions call to an allowlisted host and
// returns the response. Nothing is logged or stored; the visitor's key passes
// through in the Authorization header and goes nowhere else.
export const config = { runtime: "edge" };

const ALLOWED = new Set([
  "generativelanguage.googleapis.com",
  "api.groq.com",
  "openrouter.ai",
  "api.openai.com",
  "api.mistral.ai",
  "api.together.xyz",
  "api.cerebras.ai",
]);

export default async function handler(req) {
  if (req.method !== "POST") return new Response("POST only", { status: 405 });
  let target;
  try {
    target = new URL(req.headers.get("x-target-url") || "");
  } catch {
    return new Response("missing or bad X-Target-Url", { status: 400 });
  }
  if (target.protocol !== "https:" || !ALLOWED.has(target.hostname) || !target.pathname.endsWith("/chat/completions")) {
    return new Response(`not an allowed model endpoint: ${target.hostname}`, { status: 403 });
  }
  const body = await req.text();
  if (body.length > 400_000) return new Response("request too large", { status: 413 });
  const upstream = await fetch(target, {
    method: "POST",
    headers: { "Content-Type": "application/json", Authorization: req.headers.get("authorization") || "" },
    body,
  });
  return new Response(upstream.body, {
    status: upstream.status,
    headers: { "Content-Type": upstream.headers.get("content-type") || "application/json", "Cache-Control": "no-store" },
  });
}
