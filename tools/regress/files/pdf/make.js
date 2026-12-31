// Writes the PDF files the regression suite opens (group pdf):  node make.js
// They are committed; this is only how they were made.
const fs = require('fs'), path = require('path'), crypto = require('crypto');
const here = __dirname;

const md5 = (...b) => crypto.createHash('md5').update(Buffer.concat(b)).digest();
function rc4(key, data) {
  const s = [...Array(256).keys()], out = Buffer.alloc(data.length);
  for (let i = 0, j = 0; i < 256; i++) { j = (j + s[i] + key[i % key.length]) & 255; [s[i], s[j]] = [s[j], s[i]]; }
  for (let k = 0, i = 0, j = 0; k < data.length; k++) {
    i = (i + 1) & 255; j = (j + s[i]) & 255; [s[i], s[j]] = [s[j], s[i]]; out[k] = data[k] ^ s[(s[i] + s[j]) & 255];
  }
  return out;
}
const PAD = Buffer.from('28BF4E5E4E758A4164004E56FFFA01082E2E00B6D0683E802F0CA9FE6453697A', 'hex');
const padded = p => Buffer.concat([Buffer.from(p, 'latin1'), PAD]).subarray(0, 32);

// objects: strings, or {dict, data} for streams. Number 1 is the catalog.
function write(name, objects, lock) {
  let enc = '', key = null;
  const id = md5(Buffer.from(name));
  if (lock) {  // the 40 bit scheme of PDF 1.3
    const o = rc4(md5(padded(lock.owner)).subarray(0, 5), padded(lock.user)), p = Buffer.alloc(4);
    p.writeInt32LE(lock.permissions);
    key = md5(padded(lock.user), o, p, id).subarray(0, 5);
    objects.push(`<< /Filter /Standard /V 1 /R 2 /O <${o.toString('hex')}> /U <${rc4(key, PAD).toString('hex')}> /P ${lock.permissions} >>`);
    enc = ` /Encrypt ${objects.length} 0 R`;
  }
  const parts = [Buffer.from('%PDF-1.5\n%\xE2\xE3\xCF\xD3\n', 'latin1')], at = [];
  let size = parts[0].length;
  const put = b => { b = Buffer.isBuffer(b) ? b : Buffer.from(b, 'latin1'); parts.push(b); size += b.length; };
  objects.forEach((o, i) => {
    at.push(size);
    put(`${i + 1} 0 obj\n`);
    if (typeof o === 'string') put(o);
    else {
      let data = Buffer.from(o.data, 'latin1');
      if (key) data = rc4(md5(key, Buffer.from([i + 1 & 255, i + 1 >> 8, 0, 0, 0])).subarray(0, 10), data);
      put(`<< ${o.dict} /Length ${data.length} >>\nstream\n`); put(data); put('\nendstream');
    }
    put('\nendobj\n');
  });
  const xref = size;
  put(`xref\n0 ${objects.length + 1}\n0000000000 65535 f \n` + at.map(a => String(a).padStart(10, '0') + ' 00000 n \n').join(''));
  put(`trailer\n<< /Size ${objects.length + 1} /Root 1 0 R /ID [<${id.toString('hex')}> <${id.toString('hex')}>]${enc} >>\nstartxref\n${xref}\n%%EOF\n`);
  fs.writeFileSync(path.join(here, name), Buffer.concat(parts));
}

const u16 = s => '<' + [...Buffer.from(s, 'utf16le').swap16()].map(b => b.toString(16).padStart(2, '0')).join('') + '>';
const title = s => '<feff' + u16(s).slice(1);
const lines = (list, x = 72, y = 720, font = 'F1', size = 14, lead = 20) =>
  `BT /${font} ${size} Tf ${lead} TL ${x} ${y} Td\n` + list.map(l => (font === 'F2' ? u16(l) : `(${l.replace(/[\\()]/g, '\\$&')})`) + ' Tj T*').join('\n') + '\nET\n';
const FONTS = '<< /Font << /F1 3 0 R /F2 4 0 R >> >>';
const fonts = ['<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>',
  '<< /Type /Font /Subtype /Type0 /BaseFont /STSong-Light /Encoding /UniGB-UCS2-H /DescendantFonts [5 0 R] >>',
  '<< /Type /Font /Subtype /CIDFontType0 /BaseFont /STSong-Light /CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 2 >> /DW 1000 /FontDescriptor 6 0 R >>',
  '<< /Type /FontDescriptor /FontName /STSong-Light /Flags 6 /FontBBox [-25 -254 1000 880] /ItalicAngle 0 /Ascent 880 /Descent -120 /CapHeight 880 /StemV 93 >>'];
// pages: {text, extra (of the page's dictionary)}; more: objects after them; root: of the catalog
function book(name, pages, {more = [], root = '', lock} = {}) {
  const first = 7, o = [`<< /Type /Catalog /Pages 2 0 R ${root} >>`,
    `<< /Type /Pages /Count ${pages.length} /Kids [${pages.map((_, i) => first + 2 * i + ' 0 R').join(' ')}] >>`, ...fonts];
  pages.forEach((p, i) => {
    o.push(`<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources ${FONTS} /Contents ${first + 2 * i + 1} 0 R ${p.extra || ''} >>`);
    o.push({dict: '', data: p.text});
  });
  write(name, [...o, ...more], lock);
}
const page = i => 7 + 2 * (i - 1);  // the object of page i

// 12 pages: outline, links, a divided word, Chinese in a font that is not embedded, two columns, a turned and a cropped page
{
  const pages = [];
  for (let i = 1; i <= 12; i++) pages.push({text: lines([`Page ${i} of the book`, `needle number ${i}`, 'The quick brown fox jumps.'])});
  pages[0].text += lines(['See page 9', 'https://example.com/plain']  , 72, 600);
  pages[0].extra = `/Annots [<< /Type /Annot /Subtype /Link /Border [0 0 0] /Rect [70 595 150 615] /Dest [${page(9)} 0 R /XYZ 0 400 0] >>
    << /Type /Annot /Subtype /Link /Border [0 0 0] /Rect [70 640 200 655] /A << /S /URI /URI (https://example.com/a?b=1) >> >>]`;
  pages[1].text = lines(['A word can be divi-', 'ded at the end of a line.', 'Two words   apart.']);
  pages[2].text = lines(['第三页的中文，用于检查查找和复', '制。结尾 end'], 72, 720, 'F2') ;
  pages[3].text = lines(['left one', 'left two', 'left three'], 72) + lines(['right one', 'right two', 'right three'], 340);
  pages[4].text = lines(['Turned page']); pages[4].extra = '/Rotate 90';
  pages[5].text = lines(['Cropped page'], 200, 500); pages[5].extra = '/CropBox [150 300 450 600]';
  const n = 7 + 24, mark = (t, p, y, rest) => `<< /Title ${title(t)} /Dest [${page(p)} 0 R /XYZ 0 ${y} 0] ${rest} >>`;
  book('book.pdf', pages, {root: `/Outlines ${n} 0 R`, more: [
    `<< /Type /Outlines /First ${n + 1} 0 R /Last ${n + 4} 0 R /Count 4 >>`,
    mark('第一章 开始', 1, 792, `/Parent ${n} 0 R /Next ${n + 4} 0 R /First ${n + 2} 0 R /Last ${n + 3} 0 R /Count 2`),
    mark('1.1 Words', 2, 700, `/Parent ${n + 1} 0 R /Next ${n + 3} 0 R`),
    mark('1.2 中文', 3, 792, `/Parent ${n + 1} 0 R /Prev ${n + 2} 0 R`),
    mark('Chapter 2', 9, 400, `/Parent ${n} 0 R /Prev ${n + 1} 0 R`)]});
  // the same file with a page less, for a file that changes while it is open
  book('book2.pdf', pages.slice(0, 11).map((p, i) => i ? p : {text: lines(['Changed on disk'])}));
}
book('locked.pdf', [{text: lines(['Behind a password'])}], {lock: {user: 'open', owner: 'owner', permissions: -4}});
book('nocopy.pdf', [{text: lines(['Not to be copied'])}], {lock: {user: '', owner: 'owner', permissions: -20}});
book('scan.pdf', [{text: '0.2 g 100 100 400 600 re f\n'}, {text: '0.5 g 100 100 200 200 re f\n'}]);
// a form: a text field and its value, without an appearance of its own
{
  const n = 9;
  book('form.pdf', [{text: '', extra: `/Annots [${n} 0 R]`}], {root: `/AcroForm << /Fields [${n} 0 R] /NeedAppearances true /DA (/Helv 24 Tf 0 g) /DR << /Font << /Helv 3 0 R >> >> >>`,
    more: ['<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /V (FILLED IN VALUE) /DA (/Helv 24 Tf 0 g) /F 4 /Rect [72 650 540 700] /P 7 0 R >>']});
}
fs.writeFileSync(path.join(here, 'broken.pdf'), '%PDF-1.7\nnothing of a PDF follows\n');
fs.writeFileSync(path.join(here, 'notpdf.pdf'), 'version https://git-lfs.github.com/spec/v1\nsize 12345\n');
