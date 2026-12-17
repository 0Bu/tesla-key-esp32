#!/usr/bin/env node
// Deterministic project-agent instruction, skill, script, and reviewer contract.
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

function die(code, message) {
  console.error(`agent-config: ${message}`);
  process.exit(code);
}

function positiveInteger(value, label) {
  if (!/^[1-9][0-9]*$/.test(String(value))) die(2, `${label} must be a positive integer`);
  return Number(value);
}

function readJson(file, label) {
  let source;
  try { source = fs.readFileSync(file, "utf8"); }
  catch (error) { die(2, `cannot read ${label}: ${error.message}`); }
  try { return JSON.parse(source); }
  catch (error) { die(2, `${label} is not valid JSON: ${error.message}`); }
}

function normalizeProse(text) {
  return text.replace(/\s+/g, " ").trim();
}

function proseSentences(text) {
  const protectedDots = normalizeProse(text).replaceAll(".md", "__DOT_MD__");
  return protectedDots.split(/(?<=[.!?])\s+/).map((sentence) =>
    sentence.replaceAll("__DOT_MD__", ".md")
  );
}

function restrictedFrontmatter(file, label) {
  let text;
  try { text = fs.readFileSync(file, "utf8"); }
  catch (error) { die(1, `${label} is unreadable: ${error.message}`); }
  const lines = text.split(/\r?\n/);
  if (lines[0] !== "---") die(1, `${label} has no YAML frontmatter`);
  const end = lines.indexOf("---", 1);
  if (end < 0) die(1, `${label} has unterminated YAML frontmatter`);
  const values = new Map();
  for (const line of lines.slice(1, end)) {
    if (!line.trim()) continue;
    const match = line.match(/^([A-Za-z0-9_-]+):\s*(.+)$/);
    if (!match) die(1, `${label} has invalid restricted YAML frontmatter`);
    if (values.has(match[1])) die(1, `${label} duplicates frontmatter key ${match[1]}`);
    values.set(match[1], match[2].trim());
  }
  const body = lines.slice(end + 1).join("\n").trim();
  if (!body) die(1, `${label} has an empty body`);
  return { text, values, body };
}

function unquoteYamlScalar(value, label) {
  if (!value) return value;
  if (value.startsWith('"')) {
    try {
      const parsed = JSON.parse(value);
      if (typeof parsed === "string") return parsed;
    } catch { die(1, `${label} has invalid quoted frontmatter scalar`); }
  }
  return value;
}

const root = path.resolve(
  process.env.AGENT_CONFIG_ROOT || path.join(path.dirname(fileURLToPath(import.meta.url)), "../.."),
);
const repoPath = (relative) => path.join(root, ...relative.split("/"));
const budget = positiveInteger(process.env.AGENT_INSTRUCTIONS_BUDGET_BYTES || "24000", "AGENTS budget");

function regularFile(relative, label) {
  let stat;
  try { stat = fs.statSync(repoPath(relative)); }
  catch { die(1, `${label} is missing: ${relative}`); }
  if (!stat.isFile()) die(1, `${label} is not a regular file: ${relative}`);
}

for (const [retired, msg] of [
  [".claude", ".claude metadata must remain retired; use AGENTS.md, .agents and tools/agent-hooks"],
  [".codex", ".codex metadata must remain retired; use AGENTS.md, .agents and tools/agent-hooks"],
  [".agents/subagents.json", ".agents/subagents.json must remain retired; edit .agents/agents/*.md directly"],
  [".mcp.json", ".mcp.json must remain retired; configure MCP servers in Antigravity user/plugin config"],
]) {
  if (fs.existsSync(repoPath(retired))) die(1, msg);
}

regularFile("AGENTS.md", "canonical instructions");
const agentsSize = fs.statSync(repoPath("AGENTS.md")).size;
if (agentsSize > budget) die(1, `AGENTS.md is ${agentsSize} bytes, over the ${budget}-byte budget`);

function directoryNames(relative) {
  try {
    return fs.readdirSync(repoPath(relative), { withFileTypes: true })
      .filter((entry) => entry.isDirectory()).map((entry) => entry.name).sort();
  } catch { die(1, `directory is missing: ${relative}`); }
}

const canonicalSkills = directoryNames(".agents/skills");
const highRiskSkills = new Set(["deploy", "deploy-bench", "flash-esp32", "ship", "usb-recovery"]);
const readOnlySkills = new Set([
  "device-diag", "mock-test", "ota-release-verify", "pr-hygiene", "project-review",
  "skill-audit", "vehicle-command-audit",
]);
const ownerContracts = new Map([
  ["project-review", [
    "[`AGENTS.md`](../../../AGENTS.md) owns runner policy, authorization, safety, evidence, and review contracts.",
    "[`docs/USER_GUIDE.md`](../../../docs/USER_GUIDE.md) owns hardware and operation.",
    "[`docs/API.md`](../../../docs/API.md) owns HTTP API, commands, and MQTT topics.",
    "[`docs/DEVELOPMENT.md`](../../../docs/DEVELOPMENT.md) owns build contracts.",
    "[`docs/ARCHITECTURE.md`](../../../docs/ARCHITECTURE.md) owns telemetry, MQTT, sleep/link state, pairing, and OTA.",
    "[`docs/MCP.md`](../../../docs/MCP.md) owns MCP tools.",
    "[`docs/SECURITY.md`](../../../docs/SECURITY.md) owns NVS, signing, and exposure.",
  ]],
  ["device-diag", [
    "[`docs/ARCHITECTURE.md`](../../../docs/ARCHITECTURE.md) owns pairing lifecycle and invalidation.",
  ]],
  ["vehicle-command-audit", [
    "[`docs/API.md`](../../../docs/API.md) owns the HTTP command catalog.",
    "[`docs/ARCHITECTURE.md`](../../../docs/ARCHITECTURE.md) owns link-state and pairing semantics.",
    "[`docs/MCP.md`](../../../docs/MCP.md) owns MCP tools.",
    "`AGENTS.md` owns only runner policy and safety boundaries.",
  ]],
]);
const deepOwnerTerms = /(?:HTTP|\bAPI\b|(?<![-/])\bcommands?\b|\bMCP\b|\bNVS\b|\bMQTT\b|link-state|pairing)/i;
const usbContradictions = [
  /USB-write approval[^.!?]*(?:also\s+)?(?:authorizes|allows|permits|covers|includes|is sufficient for)[^.!?]*(?:live verification|HTTP|GET)/i,
  /(?:live verification|HTTP requests?|(?:GET|POST|HTTP) endpoints?)[^.!?]*(?:without (?:separate )?(?:approval|authorization)|(?:requires?|needs?) no (?:separate )?(?:approval|authorization)|need not (?:be )?(?:approved|authorized))/i,
  /(?:GET|POST) \/ota\/check[^.!?]*(?:is not|isn't|not) state-changing/i,
  /(?:(?:approval|authorization)[^.!?]*(?:absent|missing|not obtained)|without (?:separate )?(?:approval|authorization))[^.!?]*(?:continue|proceed|run|contact|send|request)/i,
];
const featureDocsScopeTokens = [
  "main/", "test/", "sdkconfig.defaults*", "partitions.csv", "AGENTS.md", ".agents/",
  ".github/PULL_REQUEST_TEMPLATE.md",
  "tools/agent-hooks/", "tools/agent-config/", "docs/index.html", "installer-bootstrap.mjs",
  "serial-port-release.mjs", "web-installer.mjs", "docs/vendor/",
  "build,signed-pr-preview,pr-preview-cleanup,pr-policy,bench-acceptance", "scripts/release-relevance.sh",
];
const prHygieneContracts = [
  "### `PRIVACY-LEAK`", "### `LANGUAGE`", "at PR creation, every push, and merge",
  "192.0.2.0/24", "198.51.100.0/24", "203.0.113.0/24", "2001:db8::/32",
  "- [x] `$pr-hygiene` clean — content gate @ <full-40-hex-sha>",
];
const shipMergeGateContracts = [
  "- [x] $project-review clean — merge gate @ <sha>",
  "- [x] $pr-hygiene clean — content gate @ <sha>",
  "- [x] $feature-docs synced — merge gate @ <sha>",
  "- [x] $vehicle-command-audit clean — merge gate @ <sha>",
  "`$project-review` does not establish `$pr-hygiene` readiness",
  "scripts/ship-deliver.sh",
];
const skillScriptLinks = new Map([
  ["ship", "scripts/ship-deliver.sh"],
  ["usb-recovery", "scripts/usb-recovery.sh"],
  ["ota-release-verify", "scripts/ota-release-verify.sh"],
  ["flash-esp32", "scripts/flash-esp32.sh"],
]);

let idfComponentYml = null;
try { idfComponentYml = fs.readFileSync(repoPath("main/idf_component.yml"), "utf8"); } catch {}
const teslaBlePinMatch = idfComponentYml
  ? idfComponentYml.match(/git:\s*"https:\/\/github\.com\/yoziru\/tesla-ble\.git"\s+version:\s*"([^"]+)"/)
  : null;

for (const name of canonicalSkills) {
  const canonical = restrictedFrontmatter(
    repoPath(`.agents/skills/${name}/SKILL.md`), `canonical skill ${name}`,
  );
  if (canonical.values.get("name") !== name) die(1, `skill ${name} frontmatter name mismatch`);
  if (!canonical.values.get("description")) die(1, `skill ${name} needs a description`);
  if ([...canonical.values.keys()].sort().join("\0") !== "description\0name") {
    die(1, `canonical skill ${name} frontmatter keys must be exactly name and description`);
  }
  if (new RegExp(`(^|[\\s\\x60(])/${name}(?=$|[\\s\\x60.,;)])`, "m").test(canonical.text)) {
    die(1, `canonical skill ${name} uses legacy /${name} invocation`);
  }
  if (!canonical.text.includes(`$${name}`)) die(1, `canonical skill ${name} must identify itself as $${name}`);
  if (highRiskSkills.has(name) && !/explicit user (?:authorization|approval)|user explicitly authoriz/is.test(canonical.text)) {
    die(1, `high-risk skill ${name} must require explicit user authorization`);
  }
  if (readOnlySkills.has(name) && !/read-only|does not (?:edit|modify)|must not (?:edit|modify)/is.test(canonical.text)) {
    die(1, `review/diagnostic skill ${name} must state its read-only boundary`);
  }
  const linkedScript = skillScriptLinks.get(name);
  if (linkedScript && !canonical.text.includes(linkedScript)) {
    die(1, `skill ${name} must reference its extracted script ${linkedScript}`);
  }
  if (name === "usb-recovery") {
    const normalized = normalizeProse(canonical.text);
    for (const required of [
      "The USB-write approval does not authorize live verification.",
      "Before any HTTP request, obtain separate explicit user approval for the exact recovered device/IP and the named HTTP methods and endpoints.",
      "`POST /ota/check` is state-changing and must be named explicitly in that live approval.",
      "Do not run this section merely because the USB recovery was approved.",
      "If that approval is absent, stop after the verified USB write and report that live recovery acceptance remains pending.",
    ]) {
      if (!normalized.includes(required)) die(1, "canonical usb-recovery skill is missing the exact live-verification contract");
    }
    if (proseSentences(canonical.text).some((s) => usbContradictions.some((re) => re.test(s)))) {
      die(1, "canonical usb-recovery skill contradicts the live-verification contract");
    }
  }
  if (name === "pr-hygiene") {
    const normalized = normalizeProse(canonical.text);
    if (prHygieneContracts.some((r) => !normalized.includes(r))) {
      die(1, "pr-hygiene is missing a privacy/language gate contract");
    }
  }
  if (name === "ship") {
    const normalized = normalizeProse(canonical.text);
    if (shipMergeGateContracts.some((r) => !normalized.includes(r))) {
      die(1, "ship is missing a merge-gate contract");
    }
  }
  const requiredOwners = ownerContracts.get(name);
  if (requiredOwners) {
    const normalized = normalizeProse(canonical.text);
    if (requiredOwners.some((r) => !normalized.includes(r))) {
      die(1, `${name} is missing an exact documentation-owner contract`);
    }
    if (proseSentences(canonical.text).some((s) => /AGENTS\.md/i.test(s) && deepOwnerTerms.test(s))) {
      die(1, `canonical ${name} assigns a deep technical catalog to compact AGENTS.md`);
    }
  }
  if (["feature-docs", "skill-audit"].includes(name)) {
    const scopeText = name === "feature-docs" ? canonical.text :
      canonical.text.match(/\*\*`\$feature-docs`\*\*[\s\S]*?(?=\n- \*\*`\$|\n### |\n## |$)/)?.[0] || "";
    if (featureDocsScopeTokens.some((r) => !scopeText.includes(r))) {
      die(1, `${name} feature-docs checklist omits a relevance-scope path`);
    }
  }
  if (["vehicle-command-audit", "skill-audit", "project-review"].includes(name)) {
    if (teslaBlePinMatch && !canonical.text.includes(teslaBlePinMatch[1])) {
      die(1, `canonical ${name} pin assertion does not match idf_component.yml pin (${teslaBlePinMatch[1]})`);
    }
  }
  if (["project-review", "skill-audit"].includes(name)) {
    const textLower = canonical.text.toLowerCase();
    for (const token of [
      "step 0 — pin the baseline", "git fetch origin", "fail-fast on divergence", "state reviewed sha in report",
    ]) {
      if (!textLower.includes(token)) die(1, `canonical ${name} is missing baseline pinning contract: ${token}`);
    }
  }
}

// Validate extracted executable delivery/recovery/flash scripts directly.
const prodPinArg = "--expected-public-key-digest scripts/ota-signing-public-key.sha256";
const scriptContracts = [
  ["scripts/ship-deliver.sh", [
    prodPinArg,
    'grep -E "^tesla-key-esp32-(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?-${RUN_SHA}$"',
    "VERSION=$(sed -n 's/^display_version=//p' \"$META\")",
    "(( ${#VERSION} <= 31 ))",
    '[ "$ART" = "tesla-key-esp32-$VERSION-$RUN_SHA" ]',
  ]],
  ["scripts/usb-recovery.sh", [
    prodPinArg,
    'SIGNED_ART="tesla-key-esp32-$VERSION-$SOURCE_SHA"',
    '[[ "$RELEASE_TAG" =~ ^v(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$ ]]',
    "(( ${#VERSION} <= 31 ))",
    '[ "$ART" = "tesla-key-esp32-$VERSION-$RUN_SHA" ]',
  ]],
  ["scripts/flash-esp32.sh", [
    prodPinArg,
    'EXPECTED_ART="tesla-key-esp32-pr${PR}-${EXPECTED_SHA}"',
    '[[ "$VERSION" =~ ^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)-PR-([1-9][0-9]*)$ ]]',
    "(( ${#VERSION} <= 31 ))",
    '[ "${BASH_REMATCH[4]}" = "$PR" ]',
  ]],
  ["scripts/ota-release-verify.sh", [
    prodPinArg,
    '[[ "$RELEASE_TAG" =~ ^v(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$ ]]',
    "(( ${#REL} <= 31 ))",
    "(( ${#LATEST_REL} <= 31 ))",
  ]],
];
for (const [relative, requiredTokens] of scriptContracts) {
  regularFile(relative, "extracted workflow script");
  const text = fs.readFileSync(repoPath(relative), "utf8");
  for (const token of requiredTokens) {
    if (!text.includes(token)) die(1, `${relative} is missing workflow safety contract: ${token}`);
  }
}

for (const [relative, contracts] of new Map([
  ["AGENTS.md", ["`$pr-hygiene` is required at PR creation, every push, and every merge"]],
  [".github/PULL_REQUEST_TEMPLATE.md", [
    "These boxes record completed local checks, reviews and catalog sync",
    "`$local-checks` passed — pre-push verification @ <full-40-hex-sha>",
    "`$pr-hygiene` clean — content gate @ <full-40-hex-sha>",
  ]],
  ["docs/FEATURES.md", [
    "Runner-neutral agent policy and SHA-bound PR records",
    "publishing personal/private identifiers or non-English PR/docs content",
  ]],
])) {
  let text;
  try { text = normalizeProse(fs.readFileSync(repoPath(relative), "utf8")); }
  catch (error) { die(1, `${relative} is unreadable: ${error.message}`); }
  if (contracts.some((r) => !text.includes(r))) die(1, `${relative} is missing a PR-policy contract`);
}

const agentsDir = repoPath(".agents/agents");
let agentsDirStat;
try { agentsDirStat = fs.lstatSync(agentsDir); }
catch { die(1, "canonical reviewer directory is missing: .agents/agents"); }
if (agentsDirStat.isSymbolicLink() || !agentsDirStat.isDirectory()) {
  die(1, "canonical reviewer directory must be a real directory: .agents/agents");
}
const canonicalReviewerTypes = [
  "agent_config_reviewer",
  "doc_drift_checker",
  "heap_safety_reviewer",
  "multi_target_build_reviewer",
];
const expectedReviewerFiles = canonicalReviewerTypes.map((name) => `${name}.md`).sort();
const actualReviewerFiles = fs.readdirSync(agentsDir).sort();
if (expectedReviewerFiles.join("\0") !== actualReviewerFiles.join("\0")) {
  die(1, "canonical reviewer inventory differs from .agents/agents");
}
const reviewerBodies = new Map();
const expectedReviewerKeys = [
  "commandExecutionPolicy", "description", "inheritMcp", "mainAgent", "name", "subagent", "tools",
].join("\0");
for (const typeName of canonicalReviewerTypes) {
  const relative = `.agents/agents/${typeName}.md`;
  const fullPath = repoPath(relative);
  if (fs.lstatSync(fullPath).isSymbolicLink()) die(1, `unsafe reviewer registration path: ${relative}`);
  const parsed = restrictedFrontmatter(fullPath, `reviewer ${typeName}`);
  if ([...parsed.values.keys()].sort().join("\0") !== expectedReviewerKeys) {
    die(1, `reviewer ${typeName} frontmatter keys drifted`);
  }
  if (unquoteYamlScalar(parsed.values.get("name"), typeName) !== typeName) {
    die(1, `reviewer ${typeName} frontmatter name mismatch`);
  }
  const description = unquoteYamlScalar(parsed.values.get("description"), typeName);
  if (!description || !description.trim()) die(1, `reviewer ${typeName} needs a description`);
  if (parsed.values.get("mainAgent") !== "false" || parsed.values.get("subagent") !== "true") {
    die(1, `reviewer ${typeName} must remain a subagent`);
  }
  if (unquoteYamlScalar(parsed.values.get("commandExecutionPolicy"), typeName) !== "off") {
    die(1, `${typeName} commandExecutionPolicy must be off`);
  }
  if (parsed.values.get("inheritMcp") !== "false") die(1, `${typeName} must disable MCP inheritance`);
  if (parsed.values.get("tools") !== "[read_file]") {
    die(1, `${typeName} tools must remain read-only`);
  }
  reviewerBodies.set(typeName, parsed.body);
}
const multiTargetReviewer = normalizeProse(reviewerBodies.get("multi_target_build_reviewer") || "");
for (const required of [
  "prepare classifies publication relevance",
  "build-target and independent-rebuild-target each need only prepare",
  "The key-free deploy job follows publish",
  "build joins prepare and the producer matrix",
  "Independent-rebuild joins prepare and every independent target leg",
  "using the same release version",
  "Both joins can finish before the host jobs",
  "Protected publish requires both joins and both host jobs to succeed",
  "compares complete exact-source inventories and bytes before key use",
  "SHA/version-bound Actions artifact",
  "deploy consumes only that named artifact",
  "without a signing Environment, OTA key or OIDC",
]) {
  if (!multiTargetReviewer.includes(required)) {
    die(1, "multi-target reviewer is missing the independent-rebuild/publication DAG contract");
  }
}
if (teslaBlePinMatch) {
  const currentPin = teslaBlePinMatch[1];
  if (!multiTargetReviewer.includes(`yoziru/tesla-ble remains ${currentPin}`)) {
    die(1, `multi-target reviewer pin assertion does not match idf_component.yml pin (${currentPin})`);
  }
  const docDriftReviewer = normalizeProse(reviewerBodies.get("doc_drift_checker") || "");
  if (!docDriftReviewer.includes(`yoziru/tesla-ble ${currentPin}`)) {
    die(1, `doc drift checker pin assertion does not match idf_component.yml pin (${currentPin})`);
  }
}

const safety = readJson(repoPath("tools/agent-config/safety-invariants.json"), "safety invariants");
if (safety?.schema_version !== 1 || !Array.isArray(safety.invariants) || safety.invariants.length === 0) {
  die(2, "safety invariants need schema_version 1 and a non-empty invariants array");
}
const agentsText = fs.readFileSync(repoPath("AGENTS.md"), "utf8");
const invariantIds = new Set();
for (const invariant of safety.invariants) {
  if (!invariant || typeof invariant.id !== "string" || invariantIds.has(invariant.id)) {
    die(2, "safety invariant ids must be non-empty and unique");
  }
  invariantIds.add(invariant.id);
  let pattern;
  try { pattern = new RegExp(invariant.pattern, "imu"); }
  catch (error) { die(2, `invalid safety invariant ${invariant.id}: ${error.message}`); }
  if (!pattern.test(agentsText)) die(1, `safety invariant ${invariant.id} is missing from AGENTS.md`);
}

const rulesDir = repoPath(".agents/rules");
let rulesDirStat;
try { rulesDirStat = fs.lstatSync(rulesDir); }
catch { die(1, "canonical rules directory is missing: .agents/rules"); }
if (rulesDirStat.isSymbolicLink() || !rulesDirStat.isDirectory()) {
  die(1, "canonical rules directory must be a real directory: .agents/rules");
}
const expectedRuleFiles = ["ble-tesla-protocol.md", "firmware-size-budget.md"];
const actualRuleFiles = fs.readdirSync(rulesDir).sort();
if (expectedRuleFiles.join("\0") !== actualRuleFiles.join("\0")) {
  die(1, "canonical rule inventory differs from .agents/rules");
}
const allowedRuleTriggers = new Set(["always_on", "model_decision", "glob", "manual"]);
for (const fileName of expectedRuleFiles) {
  const relative = `.agents/rules/${fileName}`;
  const fullPath = repoPath(relative);
  if (fs.lstatSync(fullPath).isSymbolicLink()) die(1, `unsafe rule path: ${relative}`);
  const parsed = restrictedFrontmatter(fullPath, `rule ${fileName}`);
  const trigger = unquoteYamlScalar(parsed.values.get("trigger"), fileName);
  if (!allowedRuleTriggers.has(trigger)) die(1, `rule ${fileName} has invalid trigger`);
  const keys = [...parsed.values.keys()].sort();
  if (trigger === "glob") {
    if (keys.join("\0") !== "description\0globs\0trigger") {
      die(1, `glob rule ${fileName} frontmatter keys must be trigger, globs, and description`);
    }
    if (!unquoteYamlScalar(parsed.values.get("globs"), fileName)?.trim()) {
      die(1, `glob rule ${fileName} needs non-empty globs`);
    }
    if (!unquoteYamlScalar(parsed.values.get("description"), fileName)?.trim()) {
      die(1, `glob rule ${fileName} needs a description`);
    }
  } else if (trigger === "model_decision") {
    if (keys.join("\0") !== "description\0trigger" || !unquoteYamlScalar(parsed.values.get("description"), fileName)?.trim()) {
      die(1, `model_decision rule ${fileName} needs trigger and description`);
    }
  } else if (keys.join("\0") !== "trigger") {
    die(1, `${trigger} rule ${fileName} frontmatter keys drifted`);
  }
}

console.log(`agent-config: ${canonicalSkills.length} canonical skills, ${expectedRuleFiles.length} rules, ${scriptContracts.length} workflow scripts, ${canonicalReviewerTypes.length} reviewers and ${invariantIds.size} instruction invariants clean`);
console.log(`agent-config: AGENTS.md budget ${agentsSize}/${budget} bytes`);
