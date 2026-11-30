"""Matched AOT/C++ production string workloads."""

import json

from tools.production_cases import make_case, ranked_total

DECLARATIONS = "let textPieces: string[] = [];"
FRAGMENT = 'Aße\u0301中😀 ΟΣ İ👩\u200d💻'


def concatenate_parts(parts: str) -> str:
    return "let result = ''; " + f'for (const piece in {parts}) {{ result += piece; }}'


def string_cases() -> list[dict]:
    count = 256
    text = FRAGMENT * count
    fragment = json.dumps(FRAGMENT, ensure_ascii=False)
    setup = ('textPieces = []; '
             f'for (let i = 0; i < size; i++) {{ textPieces.push({fragment}); }}')
    body = (concatenate_parts('textPieces') +
            ' const points = result.codePoints(); let total = result.byteLength + result.length; '
            'for (let i = 0; i < points.length; i++) { total += (i + 1) * points[i]; } return total;')
    expected = len(text.encode('utf-8')) + len(text) + ranked_total(map(ord, text))
    return [make_case(f'strings/concat/{count}', count, expected,
                      setup=setup, body=body, fragment=FRAGMENT)]
