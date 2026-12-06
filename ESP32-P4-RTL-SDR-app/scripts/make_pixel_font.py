"""Build the offline web font from the same Adafruit bitmap glyphs as the LCD.
Run only when changing the font. The generated TTF is checked into web/.
See reference/LICENSE.adafruit-gfx.txt for the source font license.
"""
from pathlib import Path
import re
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen
root = Path(__file__).resolve().parents[1]
source = (root / 'src/glcdfont.h').read_text().split('font[] PROGMEM = {', 1)[1].split('};', 1)[0]
source = re.sub(r'//[^\n]*|/\*.*?\*/', '', source, flags=re.S)
data = bytes(int(v, 16) for v in re.findall(r'0x([0-9a-fA-F]{2})', source))
font = FontBuilder(800, isTTF=True)
order = ['.notdef'] + [f'c{i}' for i in range(32, 127)]
font.setupGlyphOrder(order)
glyphs = {}
for name in order:
    pen = TTGlyphPen(None)
    code = int(name[1:]) if name != '.notdef' else 63
    for x in range(5):
        for y in range(8):
            if data[code * 5 + x] & (1 << y):
                left, bottom = x * 100, 600 - y * 100
                pen.moveTo((left, bottom)); pen.lineTo((left, bottom + 100))
                pen.lineTo((left + 100, bottom + 100)); pen.lineTo((left + 100, bottom)); pen.closePath()
    glyphs[name] = pen.glyph()
font.setupGlyf(glyphs)
font.setupHorizontalMetrics({name: (600, 0) for name in order})
font.setupHorizontalHeader(ascent=700, descent=-100)
cmap = {i: f'c{i}' for i in range(32, 127)}
cmap.update({0x2212: 'c45', 0x2014: 'c45', 0x2192: 'c62', 0x00b1: 'c43', 0x00b7: 'c46'})
font.setupCharacterMap(cmap)
font.setupNameTable({'familyName': 'RF Mono', 'styleName': 'Regular', 'uniqueFontIdentifier': 'RFMono-Adafruit-1', 'fullName': 'RF Mono', 'psName': 'RFMono', 'version': 'Version 1.0', 'licenseDescription': 'Adafruit GFX bitmap source; see bundled BSD license.'})
font.setupOS2(sTypoAscender=700, sTypoDescender=-100, usWinAscent=700, usWinDescent=100)
font.setupPost(); font.setupMaxp(); font.save(root / 'web/pixel.ttf')
