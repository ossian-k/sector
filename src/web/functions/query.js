// Cloudflare Pages Function — same-origin proxy for /query.
//
// The web app calls /query on its own origin so the Worker's domain never
// ships to the browser. A _redirects "200" rewrite can't be used here: Pages
// only proxies GET through _redirects and answers 405 to a POST.
//
// SYNC_WORKER is a Service binding to the "sector" Worker (Pages project →
// Settings → Functions → Service bindings → SYNC_WORKER = sector). The request
// is forwarded in-network — no public URL, no extra internet hop. The incoming
// path is already /query, which the Worker routes on directly, so method,
// headers (X-Query-Password, Content-Type) and body pass through unchanged.
export async function onRequest(context) {
  const { request, env } = context;
  if (!env.SYNC_WORKER) {
    return new Response("SYNC_WORKER service binding not configured", { status: 500 });
  }
  return env.SYNC_WORKER.fetch(request);
}
