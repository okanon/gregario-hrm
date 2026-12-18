#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 okanon
# SPDX-License-Identifier: Apache-2.0
"""Generate THIRD_PARTY_NOTICES.md from a `west ncs-sbom` SPDX 2.3 tag-value report.

Usage:
  python3 .github/scripts/spdx_to_notices.py build/sbom_app.spdx \\
      --product "gregario-hrm firmware" --exclude app --exclude manifest \\
      -o build/THIRD_PARTY_NOTICES.md
"""

import argparse
import re
import sys
import urllib.error
import urllib.request
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path

SPDX_TEXT_URLS = (
    "https://raw.githubusercontent.com/spdx/license-list-data/main/text/{}.txt",
    "https://raw.githubusercontent.com/spdx/license-list-data/main/text/deprecated_{}.txt",
)
SCANCODE_TEXT_URL = (
    "https://raw.githubusercontent.com/aboutcode-org/scancode-toolkit/"
    "develop/src/licensedcode/data/licenses/{}.LICENSE"
)

DEFAULT_IGNORE = {
    "GPL-3.0-or-later WITH GCC-exception-3.1": (
        "GCC runtime library code, used under the GCC Runtime Library Exception"
    ),
}

ALIASES = {
    "NORDIC-5-CLAUSE": "LicenseRef-Nordic-5-Clause",
}

NO_INFO = {"", "NOASSERTION", "NONE"}
NOASSERTION = "NOASSERTION"
SCANCODE_PREFIX = "LicenseRef-scancode-"
LICENSEREF_PREFIX = "LicenseRef-"


@dataclass
class Package:
    name: str
    version: str = ""


@dataclass
class SpdxFile:
    name: str
    licenses: set[str] = field(default_factory=set)
    copyrights: set[str] = field(default_factory=set)


@dataclass
class Report:
    packages: dict[str, Package]
    files: dict[str, SpdxFile]
    file_package: dict[str, str]
    extracted: dict[str, str]


@dataclass
class Component:
    version: str = ""
    licenses: set[str] = field(default_factory=set)
    copyrights: set[str] = field(default_factory=set)


def canonical_id(license_id):
    license_id = license_id.strip()
    upper = license_id.upper()

    if upper in ALIASES:
        return ALIASES[upper]
    if upper.startswith(SCANCODE_PREFIX.upper()):
        return SCANCODE_PREFIX + license_id[len(SCANCODE_PREFIX) :].lower()
    if upper.startswith(LICENSEREF_PREFIX.upper()):
        return LICENSEREF_PREFIX + license_id[len(LICENSEREF_PREFIX) :]
    return license_id


def canonical_license(expr):
    parts = re.split(r"\s+WITH\s+", expr.strip(), flags=re.IGNORECASE)
    return " WITH ".join(canonical_id(part) for part in parts)


def split_expression(expr):
    if expr in NO_INFO:
        return {NOASSERTION}

    parts = re.split(r"\s+(?:AND|OR)\s+|[()]", expr, flags=re.IGNORECASE)
    return {canonical_license(part) for part in parts if part.strip()}


def clean_copyright(line):
    return re.sub(r"^SPDX-FileCopyrightText:\s*", "", line.strip()).strip()


def copyright_key(line):
    return re.sub(r"\s+", " ", line.rstrip(".").lower())


def dedupe_copyrights(lines):
    by_key = {}
    for line in sorted(lines):
        by_key.setdefault(copyright_key(line), line)

    keys = sorted(by_key)
    kept = [k for k in keys if not any(other != k and other.startswith(k + " ") for other in keys)]
    return sorted(by_key[k] for k in kept)


def read_tag_values(text):
    lines = iter(text.splitlines())

    for line in lines:
        if not line or line.startswith("#") or ":" not in line:
            continue

        tag, value = line.split(":", 1)
        value = value.strip()

        if value.startswith("<text>"):
            body = value[len("<text>") :]
            while "</text>" not in body:
                try:
                    body += "\n" + next(lines)
                except StopIteration:
                    break
            value = body.split("</text>", 1)[0]

        yield tag.strip(), value


def parse_report(text):
    packages = {}
    files = {}
    file_package = {}
    extracted = {}
    file_order = []

    current = None
    current_id = None
    current_package_id = None
    license_ref = None

    for tag, value in read_tag_values(text):
        if tag == "PackageName":
            current, current_id = Package(value), None
        elif tag == "FileName":
            current, current_id = SpdxFile(value), None
        elif tag == "SPDXID" and current is not None and current_id is None:
            current_id = value
            if isinstance(current, Package):
                packages[value] = current
                current_package_id = value
            else:
                files[value] = current
                file_order.append((value, current_package_id))
        elif tag == "PackageVersion" and isinstance(current, Package):
            current.version = value
        elif tag == "LicenseConcluded" and isinstance(current, SpdxFile):
            current.licenses.update(split_expression(value))
        elif tag == "FileCopyrightText" and isinstance(current, SpdxFile):
            if value not in NO_INFO:
                cleaned = (clean_copyright(line) for line in value.splitlines())
                current.copyrights.update(line for line in cleaned if line)
        elif tag == "Relationship":
            parts = value.split()
            if len(parts) == 3 and parts[1] == "CONTAINS":
                file_package[parts[2]] = parts[0]
        elif tag == "LicenseID":
            license_ref = value
        elif tag == "ExtractedText" and license_ref:
            extracted[license_ref] = value.strip()
            license_ref = None

    for file_id, package_id in file_order:
        file_package.setdefault(file_id, package_id)

    extracted = {canonical_license(k): v for k, v in extracted.items()}
    spelling = {k.upper(): k for k in extracted}
    for f in files.values():
        f.licenses = {spelling.get(lic.upper(), lic) for lic in f.licenses}

    return Report(packages, files, file_package, extracted)


def download(urls):
    for url in urls:
        try:
            with urllib.request.urlopen(url, timeout=30) as resp:
                print(f"Downloaded {url}", file=sys.stderr)
                return resp.read().decode("utf-8")
        except urllib.error.HTTPError as e:
            if e.code != 404:
                print(f"WARNING: {url}: {e}", file=sys.stderr)
        except OSError as e:
            print(f"WARNING: {url}: {e}", file=sys.stderr)
    return None


def strip_front_matter(text):
    match = re.match(r"---\n.*?\n---[ \t]*\n", text, re.DOTALL)
    return text[match.end() :] if match else text


def strip_placeholders(text):
    lines = [line for line in text.splitlines() if not re.search(r"<year>|<owner>", line)]
    return "\n".join(lines).strip()


def fetch_text(license_id, licenses_dir, offline):
    path = licenses_dir / f"{license_id}.txt"
    if path.exists():
        return path.read_text(encoding="utf-8").strip()
    if offline:
        return None

    if license_id.startswith(SCANCODE_PREFIX):
        key = license_id[len(SCANCODE_PREFIX) :].lower()
        data = download([SCANCODE_TEXT_URL.format(key)])
        data = strip_front_matter(data) if data else None
    else:
        data = download([url.format(license_id) for url in SPDX_TEXT_URLS])

    if not data:
        return None

    licenses_dir.mkdir(parents=True, exist_ok=True)
    path.write_text(data.strip() + "\n", encoding="utf-8")
    return data.strip()


def license_text(license_id, extracted, licenses_dir, offline):
    if license_id in extracted:
        return extracted[license_id]

    texts = []
    for part in license_id.split(" WITH "):
        text = fetch_text(part.strip(), licenses_dir, offline)
        if text is None:
            return None
        texts.append(strip_placeholders(text))
    return "\n\n".join(texts)


def collect_license_texts(components, extracted, licenses_dir, offline):
    texts = {}
    missing = []

    all_licenses = set().union(*(comp.licenses for _, comp in components))
    for license_id in sorted(all_licenses):
        text = license_text(license_id, extracted, licenses_dir, offline)
        if text is None:
            missing.append(license_id)
        else:
            texts[license_id] = text

    return texts, missing


def ignore_reasons(ignore_args):
    reasons = dict(DEFAULT_IGNORE)
    for item in ignore_args:
        license_id, _, reason = item.partition(":")
        reasons[license_id.strip()] = reason.strip() or "excluded"
    return reasons


def aggregate(report, exclude, reasons):
    configured = {license_id.upper(): license_id for license_id in reasons}

    components = defaultdict(Component)
    unknown = defaultdict(list)
    ignored_used = {}

    for file_id, f in report.files.items():
        package = report.packages.get(report.file_package.get(file_id), Package("unknown"))
        if package.name in exclude:
            continue

        ignored = {lic for lic in f.licenses if lic.upper() in configured}
        licenses = f.licenses - ignored
        for lic in ignored:
            license_id = configured[lic.upper()]
            ignored_used[license_id] = reasons[license_id]
        if ignored and not licenses:
            continue

        if NOASSERTION in licenses:
            unknown[package.name].append(f.name)
            licenses -= {NOASSERTION}

        comp = components[package.name]
        comp.version = package.version
        comp.licenses |= licenses
        comp.copyrights |= f.copyrights

    return components, unknown, ignored_used


def parse_extra_component(spec):
    """Parse NAME|VERSION|LICENSES|COPYRIGHT[|NOTICE_FILE] into (name, Component, notice)."""
    fields = [part.strip() for part in spec.split("|")]
    if len(fields) not in (4, 5) or not fields[0] or not fields[2]:
        raise SystemExit(
            f"ERROR: --extra-component expects NAME|VERSION|LICENSES|COPYRIGHT[|NOTICE_FILE]: {spec!r}"
        )
    name, version, licenses, copyright_line = fields[:4]
    notice = Path(fields[4]) if len(fields) == 5 and fields[4] else None
    if notice is not None and not notice.is_file():
        raise SystemExit(f"ERROR: --extra-component notice file not found: {notice}")

    comp = Component(version=version, licenses=split_expression(licenses) - {NOASSERTION})
    if copyright_line:
        comp.copyrights.add(clean_copyright(copyright_line))
    return name, comp, notice


def short_version(version):
    if version in ("", "NoneVersion"):
        return "-"
    if re.fullmatch(r"[0-9a-f]{40}", version):
        return version[:12]
    return version


def code_block(text):
    fence = "```"
    while fence in text:
        fence += "`"
    return f"{fence}text\n{text}\n{fence}"


def render(product, components, texts, missing, extra, ignored_used):
    out = [
        "# Third-Party Notices",
        "",
        f"{product} includes the third-party software listed below.",
        "This file is generated from the build's SBOM (`west ncs-sbom`); "
        "copyright notices are those found in the compiled source files.",
        "",
        "## Components",
        "",
        "| Component | Version | Licenses |",
        "|---|---|---|",
    ]
    for name, comp in components:
        licenses = ", ".join(sorted(comp.licenses)) or "-"
        out.append(f"| {name} | {short_version(comp.version)} | {licenses} |")

    if ignored_used:
        out += ["", "Not listed:", ""]
        out += [f"- {lic}: {reason}" for lic, reason in sorted(ignored_used.items())]

    out += ["", "## Copyright notices", ""]
    for name, comp in components:
        out += [f"### {name}", ""]
        if comp.copyrights:
            out += [code_block("\n".join(dedupe_copyrights(comp.copyrights))), ""]
        else:
            out += ["No copyright notice was detected in the compiled files.", ""]

    out += ["## License texts", ""]
    for license_id in sorted(set(texts) | set(missing)):
        text = texts.get(license_id, "TODO: license text not available")
        out += [f"### {license_id}", "", code_block(text), ""]

    if extra:
        out += ["## Additional notices", ""]
        for path in extra:
            text = path.read_text(encoding="utf-8", errors="replace").strip()
            out += [f"### {path.name}", "", code_block(text), ""]

    return "\n".join(out).rstrip() + "\n"


def report_problems(unknown, missing):
    for name, file_names in sorted(unknown.items()):
        print(
            f"WARNING: {len(file_names)} file(s) in {name} have no detected license:",
            file=sys.stderr,
        )
        for file_name in sorted(file_names):
            print(f"  {file_name}", file=sys.stderr)

    if missing:
        print("ERROR: no license text for: " + ", ".join(missing), file=sys.stderr)
        return 1
    return 0


def parse_args():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("spdx", type=Path, help="SPDX tag-value report from west ncs-sbom")
    ap.add_argument("-o", "--output", type=Path, default=Path("THIRD_PARTY_NOTICES.md"))
    ap.add_argument("--product", default="This firmware")
    ap.add_argument(
        "--exclude",
        action="append",
        default=[],
        help="Package name to leave out (e.g. your own application)",
    )
    ap.add_argument(
        "--ignore-license",
        action="append",
        default=[],
        metavar="ID[:REASON]",
        help="License to leave out, with the reason shown in the notice",
    )
    ap.add_argument(
        "--licenses-dir",
        type=Path,
        default=Path(".license-cache"),
        help="Work directory for downloaded license texts",
    )
    ap.add_argument("--offline", action="store_true", help="Do not download license texts")
    ap.add_argument(
        "--rename",
        action="append",
        default=[],
        metavar="OLD=NEW",
        help="Display name for a package (e.g. 'zephyr=Zephyr SDK toolchain')",
    )
    ap.add_argument(
        "--extra-notice",
        action="append",
        type=Path,
        default=[],
        help="Notice file to append verbatim (e.g. picolibc COPYING.picolibc)",
    )
    ap.add_argument(
        "--extra-component",
        action="append",
        default=[],
        metavar="NAME|VERSION|LICENSES|COPYRIGHT[|NOTICE_FILE]",
        help="Third-party code that the SBOM does not report as a component (e.g. code "
        "vendored into an excluded repository). Adds a row to the components table, its "
        "copyright notice and license texts, and appends NOTICE_FILE if given",
    )
    return ap.parse_args()


def main():
    args = parse_args()

    report = parse_report(args.spdx.read_text(encoding="utf-8"))
    reasons = ignore_reasons(args.ignore_license)
    by_name, unknown, ignored_used = aggregate(report, args.exclude, reasons)

    renames = dict(item.split("=", 1) for item in args.rename)
    named = {renames.get(name, name): comp for name, comp in by_name.items()}

    extra_notices = list(args.extra_notice)
    for spec in args.extra_component:
        name, comp, notice = parse_extra_component(spec)
        if name in named:
            raise SystemExit(f"ERROR: --extra-component {name!r} is already a component")
        named[name] = comp
        if notice is not None and notice not in extra_notices:
            extra_notices.append(notice)

    components = sorted(named.items(), key=lambda c: c[0])

    texts, missing = collect_license_texts(
        components, report.extracted, args.licenses_dir, args.offline
    )

    notice = render(args.product, components, texts, missing, extra_notices, ignored_used)
    args.output.write_text(notice, encoding="utf-8")
    print(
        f"Wrote {args.output}: {len(components)} components, {len(texts)} license texts",
        file=sys.stderr,
    )

    return report_problems(unknown, missing)


if __name__ == "__main__":
    sys.exit(main())
