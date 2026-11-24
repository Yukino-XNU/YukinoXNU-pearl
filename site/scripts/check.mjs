#!/usr/bin/env node
/**
 * Local validation for the Yukino-XNU site.
 *
 * It enforces the parts of docs/yukino-xnu-frontend-guide.md that can be
 * checked without running VitePress: sidebar and page coverage, internal
 * links, public binary files, vague status language, and explicit status
 * badge vocabulary. `npm run build` remains the authoritative dead-link and
 * rendering check.
 */
import fs from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const siteRoot = path.resolve(fileURLToPath(new URL('..', import.meta.url)))
const configPath = path.join(siteRoot, '.vitepress/config.mts')
const publicRoot = path.join(siteRoot, 'public')

const errors = []
const warnings = []
const passes = []

const fail = (message) => errors.push(message)
const warn = (message) => warnings.push(message)
const pass = (message) => passes.push(message)

const toPosix = (value) => value.split(path.sep).join('/')
const relative = (file) => toPosix(path.relative(siteRoot, file))

function walk(directory, predicate, out = []) {
  if (!fs.existsSync(directory)) return out
  for (const entry of fs.readdirSync(directory, { withFileTypes: true })) {
    const full = path.join(directory, entry.name)
    if (entry.isDirectory()) {
      if (['node_modules', 'cache', 'dist', '.git'].includes(entry.name)) continue
      walk(full, predicate, out)
    } else if (predicate(full)) {
      out.push(full)
    }
  }
  return out
}

function stripAnchors(link) {
  return link.split('#')[0].split('?')[0]
}

function isExternal(link) {
  return /^(?:[a-z][a-z0-9+.-]*:|\/\/)/i.test(link)
}

function markdownTarget(link) {
  const clean = decodeURIComponent(stripAnchors(link))
  if (!clean) return null
  const candidates = []
  if (clean.endsWith('.md')) candidates.push(clean)
  if (clean.endsWith('/')) {
    candidates.push(`${clean}index.md`)
  } else {
    candidates.push(`${clean}.md`, `${clean}/index.md`, clean)
  }
  return candidates
}

function resolveSitePath(link, fromFile = null) {
  const clean = stripAnchors(link)
  if (!clean) return null
  const decoded = decodeURIComponent(clean)
  const absolute = decoded.startsWith('/')
  const base = absolute ? siteRoot : path.dirname(fromFile || siteRoot)
  const joined = absolute ? path.join(siteRoot, decoded) : path.resolve(base, decoded)
  return { absolute, decoded, joined }
}

function fileExistsForLink(link, fromFile) {
  const resolved = resolveSitePath(link, fromFile)
  if (!resolved) return true
  const { absolute, decoded, joined } = resolved
  const candidates = markdownTarget(decoded) || []
  for (const candidate of candidates) {
    const full = absolute ? path.join(siteRoot, candidate) : path.resolve(path.dirname(fromFile || siteRoot), candidate)
    if (fs.existsSync(full) && fs.statSync(full).isFile()) return true
  }
  if (fs.existsSync(joined) && fs.statSync(joined).isFile()) return true
  if (absolute) {
    const publicCandidate = path.join(publicRoot, decoded)
    if (fs.existsSync(publicCandidate) && fs.statSync(publicCandidate).isFile()) return true
  }
  return false
}

/* ------------------------------- Markdown ------------------------------- */

const markdownFiles = walk(
  siteRoot,
  (file) =>
    file.endsWith('.md') &&
    relative(file) !== 'README.md' &&
    !relative(file).startsWith('node_modules/')
).sort()

if (!markdownFiles.length) {
  fail('No Markdown pages found.')
}

const markdownText = new Map()
for (const file of markdownFiles) {
  markdownText.set(relative(file), fs.readFileSync(file, 'utf8'))
}

const internalLinksByPage = new Map()
const inbound = new Map(markdownFiles.map((file) => [relative(file), 0]))
const pageSet = new Set(markdownText.keys())

for (const rel of pageSet) {
  if (rel.startsWith('en/')) {
    const zh = rel.slice(3)
    if (!pageSet.has(zh)) fail(`${rel}: English page has no Chinese source page (${zh})`)
  } else {
    const en = `en/${rel}`
    if (!pageSet.has(en)) fail(`${rel}: missing English mirror (${en})`)
  }
}
pass(`language pairs: ${pageSet.size / 2} pages in each locale`)

for (const file of markdownFiles) {
  const rel = relative(file)
  const text = markdownText.get(rel)
  const links = new Set()
  const markdownLinkPattern = /!?\[[^\]]*\]\(([^)\s]+)(?:\s+["'][^"']*["'])?\)/g
  let match
  while ((match = markdownLinkPattern.exec(text))) {
    links.add(match[1])
  }
  const htmlPattern = /\b(?:href|src)=["']([^"']+)["']/g
  while ((match = htmlPattern.exec(text))) {
    links.add(match[1])
  }
  internalLinksByPage.set(rel, [...links])

  for (const link of links) {
    if (link.startsWith('#') || isExternal(link)) continue
    const target = stripAnchors(link)
    if (!target) continue
    if (
      rel.startsWith('en/') &&
      link.startsWith('/') &&
      !link.startsWith('/en/') &&
      !['/logo.jpg', '/logo-64.png', '/logo-192.png'].includes(target)
    ) {
      fail(`${rel}: English page links to a non-English internal path: ${link}`)
    }
    if (!fileExistsForLink(link, file)) {
      fail(`${rel}: link target does not exist: ${link}`)
    } else {
      const resolved = resolveSitePath(link, file)
      let targetRel = null
      if (resolved) {
        const candidates = markdownTarget(resolved.decoded) || []
        for (const candidate of candidates) {
          const full = resolved.absolute
            ? path.join(siteRoot, candidate)
            : path.resolve(path.dirname(file), candidate)
          if (fs.existsSync(full) && fs.statSync(full).isFile()) {
            targetRel = relative(full)
            break
          }
        }
      }
      if (targetRel && inbound.has(targetRel) && targetRel !== rel) {
        inbound.set(targetRel, inbound.get(targetRel) + 1)
      }
    }
  }
}

/* ------------------------------- Config ------------------------------- */

if (!fs.existsSync(configPath)) {
  fail('.vitepress/config.mts is missing.')
} else {
  const config = fs.readFileSync(configPath, 'utf8')
  const configLinks = [...config.matchAll(/link:\s*['"]([^'"]+)['"]/g)]
    .map((entry) => entry[1])
    .filter((link) => link.startsWith('/'))
  const configured = new Set()
  for (const link of new Set(configLinks)) {
    if (!fileExistsForLink(link)) {
      fail(`.vitepress/config.mts: link target does not exist: ${link}`)
      continue
    }
    const resolved = resolveSitePath(link)
    const candidates = markdownTarget(resolved.decoded) || []
    for (const candidate of candidates) {
      const full = path.join(siteRoot, candidate)
      if (fs.existsSync(full) && fs.statSync(full).isFile()) {
        configured.add(relative(full))
        break
      }
    }
  }
  pass(`config links: ${new Set(configLinks).size} entries`)

  for (const file of markdownFiles) {
    const rel = relative(file)
    if (rel === 'index.md') continue
    if (!configured.has(rel) && (inbound.get(rel) || 0) === 0) {
      warn(`${rel}: not reachable from config.mts or another Markdown page`)
    }
  }
}

/* ------------------------------- Public assets ------------------------------- */

const forbiddenExtensions = new Set([
  '.ipsw',
  '.dmg',
  '.iso',
  '.img',
  '.keybag',
  '.shsh2',
  '.bbfw',
  '.mbn',
  '.elf',
  '.bin',
  '.zip',
  '.7z',
  '.tar',
  '.gz',
])

if (fs.existsSync(publicRoot)) {
  const publicFiles = walk(publicRoot, () => true)
  for (const file of publicFiles) {
    const ext = path.extname(file).toLowerCase()
    const rel = relative(file)
    const size = fs.statSync(file).size
    if (forbiddenExtensions.has(ext)) {
      fail(`${rel}: forbidden binary or firmware file in public/`)
    }
    if (size > 2 * 1024 * 1024) {
      warn(`${rel}: public asset is larger than 2 MiB (${(size / 1024 / 1024).toFixed(1)} MiB)`)
    }
  }
  pass(`public assets: ${publicFiles.length} files`)
}

/* ------------------------------- Text rules ------------------------------- */

const overclaimPatterns = [
  '完整 iOS',
  '日常可用',
  '完全可用',
  '基本可用',
  'daily driver',
  'fully working',
  'fully usable',
]

const negation = /(?:不|未|避免|禁止|不是|不代表|不写|不发布|不提供)/

for (const [rel, text] of markdownText) {
  const lines = text.split(/\r?\n/)
  lines.forEach((line, index) => {
    const lower = line.toLowerCase()
    for (const pattern of overclaimPatterns) {
      if (lower.includes(pattern.toLowerCase()) && !negation.test(line)) {
        fail(`${rel}:${index + 1}: avoid overclaim "${pattern}"`)
      }
    }
    const mac = line.match(/\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b/i)
    if (mac) {
      fail(`${rel}:${index + 1}: possible MAC address "${mac[0]}"`)
    }
  })

  const badgePattern = /class="yx-status ([a-z-]+)"/g
  let badge
  while ((badge = badgePattern.exec(text))) {
    if (!['verified', 'host', 'wip', 'todo', 'na'].includes(badge[1])) {
      fail(`${rel}: unknown status badge "${badge[1]}"`)
    }
  }
}

/* ------------------------------- Frontmatter ------------------------------- */

for (const file of markdownFiles) {
  const rel = relative(file)
  const text = markdownText.get(rel)
  if (!text.startsWith('---')) {
    warn(`${rel}: missing frontmatter (title / description recommended)`)
  }
}

/* ------------------------------- Summary ------------------------------- */

console.log('\nYukino-XNU site check\n')
for (const message of passes) console.log(`  PASS  ${message}`)
for (const message of warnings) console.log(`  WARN  ${message}`)
for (const message of errors) console.log(`  FAIL  ${message}`)

const checked = markdownFiles.length
console.log(
  `\n${checked} Markdown pages, ${errors.length} error(s), ${warnings.length} warning(s)\n`
)

if (errors.length) process.exit(1)
