"""Validate changed Markdown and README assets on the tested source tree."""
import hashlib
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import sys
from urllib.parse import unquote, urlsplit
from xml.dom import Node

from defusedxml import minidom
from defusedxml.common import DefusedXmlException
from markdown_it import MarkdownIt
from PIL import Image
import tinycss2
from xml.parsers.expat import ExpatError

from firmware_ci import ASSETS, ROOT, docs_path, read_plan

MARKDOWN = MarkdownIt('commonmark', {'html': True})
SVG = 'http://www.w3.org/2000/svg'
XLINK = 'http://www.w3.org/1999/xlink'
XML = 'http://www.w3.org/XML/1998/namespace'
XMLNS = 'http://www.w3.org/2000/xmlns/'
SVG_ELEMENTS = set('''
    svg g defs symbol use a title desc metadata style switch view
    path rect circle ellipse line polyline polygon image text tspan textPath
    linearGradient radialGradient stop pattern clipPath mask marker filter
    feBlend feColorMatrix feComponentTransfer feComposite feConvolveMatrix
    feDiffuseLighting feDisplacementMap feDistantLight feDropShadow feFlood
    feFuncA feFuncB feFuncG feFuncR feGaussianBlur feMerge feMergeNode
    feMorphology feOffset fePointLight feSpecularLighting feSpotLight feTile
    feTurbulence
'''.split())
SVG_CSS_ATTRIBUTES = set('clip-path color-profile cursor fill filter marker marker-start marker-mid '
                         'marker-end mask stroke'.split())
CSS_FUNCTIONS = set('rgb rgba hsl hsla calc translate translatex translatey scale scalex scaley '
                    'rotate skew skewx skewy matrix'.split())


class HtmlLinks(HTMLParser):
    def __init__(self):
        super().__init__()
        self.links = []
        self.anchors = set()

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        for name in ('id', 'name') if tag == 'a' else ('id',):
            if values.get(name):
                self.anchors.add(values[name])
        for name in ('href', 'src'):
            if values.get(name):
                self.links.append(values[name])
        if values.get('srcset'):
            for entry in values['srcset'].split(','):
                if fields := entry.split():
                    self.links.append(fields[0])


def markdown_references(path):
    tokens = MARKDOWN.parse(path.read_text(encoding='utf-8-sig'))
    html = HtmlLinks()
    headings = set()
    anchor_counts = {}
    links = []
    for index, token in enumerate(tokens):
        if token.type == 'heading_open':
            title = ''.join(child.content for child in (tokens[index + 1].children or ())
                            if child.type in ('text', 'code_inline', 'image'))
            slug = re.sub(r'[^\w -]', '', title.lower()).replace(' ', '-')
            count = anchor_counts.get(slug, 0)
            candidate = slug if count == 0 else f'{slug}-{count}'
            while candidate in headings:
                count += 1
                candidate = f'{slug}-{count}'
            headings.add(candidate)
            anchor_counts[slug] = count + 1
        for child in (token, *(token.children or ())):
            if child.type == 'link_open':
                links.append(child.attrGet('href'))
            elif child.type == 'image':
                links.append(child.attrGet('src'))
            elif child.type in ('html_block', 'html_inline'):
                html.feed(child.content)
    return headings | html.anchors, links + html.links


def local_link(root, document, link, anchors):
    url = urlsplit(link)
    if url.scheme or url.netloc:
        if url.scheme and url.scheme not in ('http', 'https', 'mailto'):
            raise ValueError(f'unsupported link scheme: {link}')
        return
    relative = unquote(url.path)
    target = ((document.parent / relative) if relative else document).resolve()
    if not target.is_relative_to(root) or not target.exists():
        raise ValueError(f'missing or out-of-tree link: {link}')
    if url.fragment and target.suffix.lower() == '.md':
        if target not in anchors:
            anchors[target] = markdown_references(target)[0]
        if unquote(url.fragment) not in anchors[target]:
            raise ValueError(f'missing Markdown anchor: {link}')


def local_fragment(value, ids):
    if not value.startswith('#') or value[1:] not in ids:
        raise ValueError('SVG URL must resolve to an ID in the same image')


def check_css_tokens(tokens, ids):
    for token in tokens:
        if token.type == 'url':
            local_fragment(token.value, ids)
        elif token.type == 'function':
            if token.lower_name == 'url':
                args = [arg for arg in token.arguments if arg.type not in ('whitespace', 'comment')]
                if len(args) != 1 or args[0].type != 'string':
                    raise ValueError('invalid SVG CSS URL')
                local_fragment(args[0].value, ids)
            elif token.lower_name in CSS_FUNCTIONS:
                check_css_tokens(token.arguments, ids)
            else:
                raise ValueError(f'unsupported SVG CSS function: {token.name}')
        elif token.type in ('error', 'at-keyword', '[] block', '{} block', '() block'):
            raise ValueError('invalid SVG CSS or CSS at-rule')


def check_declarations(tokens, ids):
    for declaration in tinycss2.parse_declaration_list(tokens, skip_whitespace=True, skip_comments=True):
        if declaration.type != 'declaration' or declaration.lower_name.startswith('--'):
            raise ValueError('unsupported SVG CSS declaration')
        check_css_tokens(declaration.value, ids)


def check_svg(path):
    with path.open('rb') as stream:
        document = minidom.parse(stream, forbid_dtd=True, forbid_entities=True, forbid_external=True)
    root = document.documentElement
    if (root.namespaceURI, root.localName) != (SVG, 'svg'):
        raise ValueError('expected SVG root element')
    elements = list(document.getElementsByTagName('*'))
    identifiers = [node.getAttribute('id') for node in elements if node.hasAttribute('id')]
    ids = set(identifiers)
    if '' in ids or len(ids) != len(identifiers):
        raise ValueError('empty or duplicate SVG ID')
    for parent in [document, *elements]:
        if any(child.nodeType == Node.PROCESSING_INSTRUCTION_NODE for child in parent.childNodes):
            raise ValueError('SVG processing instructions are prohibited')
    for node in elements:
        if node.namespaceURI != SVG or node.localName not in SVG_ELEMENTS:
            raise ValueError(f'prohibited SVG element: {node.tagName}')
        for attribute in node.attributes.values():
            namespace, name = attribute.namespaceURI, attribute.localName
            if namespace == XMLNS:
                continue
            if name.lower().startswith('on') or (namespace, name) == (XML, 'base'):
                raise ValueError(f'prohibited SVG attribute: {attribute.name}')
            if name == 'href' and namespace in (None, XLINK):
                local_fragment(attribute.value, ids)
            elif namespace not in (None, XML) or name in ('src', 'srcset'):
                raise ValueError(f'unsupported SVG attribute: {attribute.name}')
            elif name == 'style':
                check_declarations(attribute.value, ids)
            elif name in SVG_CSS_ATTRIBUTES:
                check_css_tokens(tinycss2.parse_component_value_list(attribute.value), ids)
        if node.localName == 'style':
            text = ''.join(child.data for child in node.childNodes if child.nodeType in
                           (Node.TEXT_NODE, Node.CDATA_SECTION_NODE))
            for rule in tinycss2.parse_stylesheet(text, skip_comments=True, skip_whitespace=True):
                if rule.type != 'qualified-rule':
                    raise ValueError('prohibited SVG CSS at-rule or invalid stylesheet')
                check_declarations(rule.content, ids)


def check_raster(path):
    expected = {'.png': 'PNG', '.webp': 'WEBP'}[path.suffix]
    with Image.open(path, formats=[expected]) as image:
        image.verify()
    with Image.open(path, formats=[expected]) as image:
        for index in range(image.n_frames):
            image.seek(index)
            image.load()


def check_provenance(root, manifest):
    data = json.loads(manifest.read_text(encoding='utf-8'))
    assets = data.get('assets') if isinstance(data, dict) else None
    if not isinstance(assets, list):
        raise ValueError('provenance.json requires an assets array')
    seen = set()
    for entry in assets:
        path = entry.get('path') if isinstance(entry, dict) else None
        if (not isinstance(path, str) or not ASSETS.fullmatch(path) or
                Path(path).as_posix() != path or '..' in Path(path).parts or path in seen):
            raise ValueError(f'invalid or repeated provenance asset path: {path}')
        seen.add(path)
        asset = root / path
        if asset.is_symlink() or not asset.resolve().is_relative_to(root) or not asset.is_file():
            raise ValueError(f'missing provenance asset: {path}')
        if 'sha256' in entry:
            with asset.open('rb') as stream:
                actual = hashlib.file_digest(stream, 'sha256').hexdigest()
            if actual != entry['sha256']:
                raise ValueError(f'provenance SHA-256 mismatch: {path}')


def check_paths(root, paths):
    anchors = {}
    failures = []
    for name in paths:
        path = root / name
        try:
            if not docs_path(name):
                raise ValueError('path is outside the documentation allowlist')
            if path.is_symlink() or not path.resolve().is_relative_to(root):
                raise ValueError('documentation must be a regular in-tree file')
            if not path.exists():
                continue
            if not path.is_file():
                raise ValueError('documentation must be a regular file')
            if path.suffix == '.md':
                anchors[path], links = markdown_references(path)
                for link in links:
                    local_link(root, path, link, anchors)
            elif path.suffix == '.svg':
                check_svg(path)
            elif path.suffix in ('.png', '.webp'):
                check_raster(path)
        except (ValueError, OSError, DefusedXmlException, ExpatError, Image.DecompressionBombError) as error:
            failures.append(f'{name}: {error}')
    provenance = root / 'assets/readme/provenance.json'
    if any(name.startswith('assets/readme/') for name in paths):
        try:
            if provenance.is_symlink():
                raise ValueError('asset provenance must be a regular in-tree file')
            if provenance.is_file():
                check_provenance(root, provenance)
        except (ValueError, OSError) as error:
            failures.append(f'assets/readme/provenance.json: {error}')
    return failures


def main():
    plan = read_plan(Path(sys.argv[1]))
    if plan['route'] != 'docs' or not plan['paths']:
        raise SystemExit('Missing documentation CI plan')
    errors = check_paths(ROOT, plan['paths'])
    if errors:
        raise SystemExit('\n'.join(errors))
    print(f"Documentation checks passed for {len(plan['paths'])} changed paths")


if __name__ == '__main__':
    main()
