"""Owned string construction and Unicode operations using a fixed mixed corpus."""

import json

DECLARATIONS = "let extendedText: string = ''; let textPieces: string[] = [];"
UNIT = 'Aße\u0301中😀 ΟΣ İ👩\u200d💻'
CLUSTERS = ['A', 'ß', 'e\u0301', '中', '😀', ' ', 'Ο', 'Σ', ' ', 'İ', '👩\u200d💻']


def concatenate_parts(parts: str) -> str:
    return "let result = ''; " + f'for (const piece in {parts}) {{ result += piece; }}'


def text_checksum(text):
    return len(text.encode()) + len(text) + sum((index + 1) * ord(value) for index, value in enumerate(text))


def string_cases():
    records = []
    for count in (16, 256):
        text = UNIT * count
        setup = ('extendedText = ' + json.dumps(text, ensure_ascii=False) + '; textPieces = []; '
                 f'for (let i = 0; i < {count}; i++) {{ textPieces.push({json.dumps(UNIT, ensure_ascii=False)}); }}')
        cases = [
            ('concat', 'Concat', concatenate_parts('textPieces') + ' ', text),
            ('interpolation', 'Interpolation', "const result = 'prefix_${extendedText}_suffix'; ", 'prefix_' + text + '_suffix'),
            ('join', 'Join', "const result = textPieces.join('|'); ", '|'.join([UNIT] * count)),
            ('builder', 'Builder', 'const builder = String(); for (const piece in textPieces) { builder.append(piece); } const result = builder.toString(); ', text),
            ('unicode/lower', 'Lower', 'const result = extendedText.toLowerCase(); ', text.lower()),
            ('unicode/upper', 'Upper', 'const result = extendedText.toUpperCase(); ', text.upper()),
            ('unicode/grapheme_slice', 'GraphemeSlice', f'const result = extendedText.graphemeSlice({count}, {count * 2}); ', ''.join((CLUSTERS * count)[count:count * 2])),
        ]
        for name, operation, body, result in cases:
            body += 'const points = result.codePoints(); let total = result.byteLength + result.length; '
            body += 'for (let i = 0; i < points.length; i++) { total += (i + 1) * points[i]; } return total;'
            records.append(dict(name=f'strings/{name}/{count}', kind='String', family='Strings',
                size=count, expected=text_checksum(result), setup=setup, body=body,
                string_operation=operation, text=text))
        body = 'const points = extendedText.codePoints(); let total = extendedText.byteLength + points.length; '
        body += 'for (let i = 0; i < points.length; i++) { total += (i + 1) * points[i]; } return total;'
        records.append(dict(name=f'strings/unicode/code_points/{count}', kind='String', family='Strings',
            size=count, expected=text_checksum(text), setup=setup, body=body, string_operation='CodePoints', text=text))
        body = 'const clusters = extendedText.graphemes(); let total = clusters.length; '
        body += 'for (let i = 0; i < clusters.length; i++) { const value = clusters[i]; total += (i + 1) * (value.byteLength + value.length); } return total;'
        expected = len(CLUSTERS) * count + sum((index + 1) * (len(value.encode()) + len(value)) for index, value in enumerate(CLUSTERS * count))
        records.append(dict(name=f'strings/unicode/graphemes/{count}', kind='String', family='Strings',
            size=count, expected=expected, setup=setup, body=body, string_operation='Graphemes', text=text))
    return records
