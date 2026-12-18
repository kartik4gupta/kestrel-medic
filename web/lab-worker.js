// Runs the wasm lab off the main thread: a verification replays the cluster
// dozens of times and would otherwise freeze the page for a second or two.
import { LabModule } from "./lab.js";

let session = null;
const ready = LabModule.load(new URL("./lab.wasm", import.meta.url)).then((mod) => {
  session = mod.newSession();
});

self.onmessage = async (e) => {
  const { id, method, args } = e.data;
  try {
    await ready;
    self.postMessage({ id, result: session.callSync(method, args) });
  } catch (err) {
    self.postMessage({ id, error: String(err?.message || err) });
  }
};
