// Construct a fresh article. Keep the source document, event handlers and
// stylesheet out of the reading surface.
function extractArticle(root) {
  const title = root.querySelector('h1') || document.querySelector('main h1, h1');
  const headline = (title && title.innerText.trim()) || document.title || 'Reader';
  const article = element('article', 'safarium-reader-article');
  const heading = element('h1');
  heading.textContent = headline;
  article.append(heading);

  const byline = [];
  const author = document.querySelector('meta[name="author"],meta[property="article:author"]');
  if (author && author.content.trim()) byline.push(author.content.trim());
  const time = root.querySelector('time[datetime],.byline');
  if (time && time.innerText.trim() && time.innerText.length < 60 && !byline.includes(time.innerText.trim()))
    byline.push(time.innerText.trim());
  if (byline.length) {
    const by = element('div', 'safarium-reader-byline');
    by.textContent = byline.join(' · ');
    article.append(by);
  }

  const body = element('div', 'safarium-reader-body');
  const skip = 'nav,footer,aside,menu,button,input,select,textarea,dialog,script,style,noscript,template,' +
    'svg,canvas,iframe,video,audio,form,[role="navigation"],[role="tablist"],[role="toolbar"],' +
    '[role="button"]:not(a),[role="dialog"],[hidden],[aria-hidden="true"],.navbox,.infobox,.reflist,' +
    '.sidebar,.comments,#comments,.breadcrumb,.social-share,.ad,.advertisement';
  function omitted(node) {
    if (node.matches(skip)) return true;
    // Link-only footers and promotional action panels can be plain divs
    // inside the article. Keep prose and ordinary numbered instructions.
    if (node.matches('div,section') &&
        /(?:^|[\s_-])(?:footer|cta|call-to-action|(?:offer|promo)[_-][\w-]*(?:claim|redeem))(?:$|[\s_-])/i.test(node.className) &&
        node.querySelector('a') && !node.querySelector('p,blockquote,figure,pre,table')) return true;
    const cs = getComputedStyle(node);
    return cs.display === 'none' || cs.visibility === 'hidden' || cs.visibility === 'collapse' || cs.opacity === '0';
  }
  function safeLink(node) {
    if (!node.hasAttribute('href') || !/^(https?:|mailto:|tel:)$/.test(node.protocol)) return null;
    const a = element('a');
    a.href = node.href;
    return a;
  }
  function image(node) {
    const src = node.currentSrc || node.src;
    if (!/^(https?:|blob:|data:image\/)/i.test(src)) return null;
    const r = node.getBoundingClientRect();
    if (!node.closest('figure') && ((node.naturalWidth || r.width) < 160 || (node.naturalHeight || r.height) < 100))
      return null;
    const img = element('img');
    img.alt = node.alt;
    img.src = src;
    return img;
  }
  function inline(source, target, marker) {
    inlineNodes(source.childNodes, target, marker);
  }
  function inlineNodes(nodes, target, marker) {
    for (const node of nodes) {
      if (node === marker) continue;
      if (node.nodeType === Node.TEXT_NODE) {
        target.append(node.data);
        continue;
      }
      if (node.nodeType !== Node.ELEMENT_NODE || omitted(node)) continue;
      const tag = node.localName;
      if (tag === 'br') { target.append(element('br')); continue; }
      if (tag === 'img') {
        const img = image(node);
        if (img) target.append(img);
        continue;
      }
      if (tag === 'ol' || tag === 'ul') {
        target.append(list(node));
        continue;
      }
      const copy = tag === 'a' ? safeLink(node)
        : /^(strong|b|em|i|code|small|sub|sup|mark|del|s|kbd|u)$/.test(tag) ? element(tag) : null;
      if (copy) target.append(copy);
      if (!copy && target.lastChild &&
          (tag === 'div' || (node.previousElementSibling && getComputedStyle(node.parentElement).display.includes('flex'))) &&
          !/\s$/.test(target.lastChild.textContent))
        target.append(' ');
      inline(node, copy || target);
    }
  }
  function list(source) {
    const result = element(source.localName);
    if (source.hasAttribute('start')) result.start = source.start;
    if (source.reversed) result.reversed = true;
    for (const item of source.children) {
      if (item.localName !== 'li' || omitted(item)) continue;
      const li = element('li');
      if (item.hasAttribute('value')) li.value = item.value;
      // Some sites draw a marker as a separate child of an already numbered list.
      const first = item.firstElementChild;
      const marker = first && first.nextElementSibling && first.localName === 'span' &&
        (/^[•·]$/.test(first.textContent.trim()) || (source.localName === 'ol' &&
         first.textContent.trim().replace(/[.)]$/, '') === String(item.hasAttribute('value') ?
           item.value : source.start + result.children.length)));
      inline(item, li, marker ? first : null);
      if (li.textContent.trim() || li.querySelector('img')) result.append(li);
    }
    return result;
  }
  const blocks = 'h1,h2,h3,h4,h5,h6,p,blockquote,ul,ol,pre,figure,img,details,table,hr';
  const containers = blocks + ',div,section';
  let count = 0;
  function collect(source, target) {
    let prose;
    for (const node of source.childNodes) {
      if (count >= 500) return;
      const text = node.nodeType === Node.TEXT_NODE;
      if (!text && (node.nodeType !== Node.ELEMENT_NODE || node === title ||
                    node.localName === 'summary' || omitted(node))) continue;
      // A disclosure may mix bare text, inline emphasis and block children.
      // Group each run of inline content without losing its place in the answer.
      if (source.localName === 'details' && (text || (!node.matches(containers) && !node.querySelector(containers)))) {
        if (!prose) prose = element('p');
        inlineNodes([node], prose);
        if (!prose.parentNode && (prose.textContent.trim() || prose.querySelector('img'))) {
          target.append(prose);
          ++count;
        }
        continue;
      }
      if (text) continue;
      prose = null;
      let tag = node.localName;
      if (tag === 'header' || tag === 'h1') continue;
      let block;
      if (tag === 'ol' || tag === 'ul') block = list(node);
      else if (tag === 'img') block = image(node);
      else if (tag === 'details') {
        block = element('details');
        const label = node.querySelector(':scope > summary');
        if (label && !omitted(label)) {
          const summary = element('summary');
          // Comment headings can include inline scripts and hidden controls.
          // Filter their descendants before flattening the disclosure label.
          inline(label, summary);
          summary.textContent = summary.textContent.trim() || 'Details';
          block.append(summary);
        }
        block.open = node.open;
        collect(node, block);
        if (!block.querySelector(':not(summary)')) continue;
      } else if (tag === 'figure') {
        const nodeImg = node.querySelector('img');
        const img = nodeImg && !omitted(nodeImg) && image(nodeImg);
        if (!img) continue;
        block = element('figure');
        block.append(img);
        const caption = node.querySelector('figcaption');
        if (caption && !omitted(caption)) {
          const label = element('figcaption');
          inline(caption, label);
          block.append(label);
        }
      } else if (tag === 'table') {
        block = element('table');
        for (const row of node.rows) {
          // HTMLTableElement.rows includes rows in hidden table sections.
          if (omitted(row) || (row.parentElement !== node && omitted(row.parentElement))) continue;
          const tr = block.insertRow();
          for (const cell of row.cells) {
            if (omitted(cell)) continue;
            const td = element(cell.localName);
            if (cell.colSpan !== 1) td.colSpan = cell.colSpan;
            if (cell.rowSpan !== 1) td.rowSpan = cell.rowSpan;
            inline(cell, td);
            tr.append(td);
          }
          if (!tr.cells.length) tr.remove();
        }
      } else {
        if (!node.matches(blocks)) {
          if (node.querySelector(containers)) {
            collect(node, target);
            continue;
          }
          // Articles often use plain divs for the lead, metadata and last paragraph.
          if (!node.matches('div,section,a') || (!target.closest('details') &&
              node.textContent.trim().length < 48 && !node.closest('header') &&
              !node.previousElementSibling?.querySelector('h2,h3') && !node.matches('a'))) continue;
          tag = 'p';
        }
        block = element(tag);
        if (node.localName === 'a') {
          const a = safeLink(node);
          if (a) { inline(node, a); block.append(a); }
        } else inline(node, block);
      }
      if (!block || (!block.textContent.trim() && !block.querySelector('img') && tag !== 'img' && tag !== 'hr')) continue;
      if (block.textContent.trim() === headline) continue;
      target.append(block);
      ++count;
    }
  }

  // The article's own header may be just outside the semantic article.
  const header = title && title.closest('header');
  if (header && (root.contains(header) || header.parentElement?.contains(root))) {
    for (let part = title.nextElementSibling; part; part = part.nextElementSibling) {
      if (part === root || part.contains(root) || part.matches('nav,aside,footer') || part.querySelectorAll('a').length > 1) break;
      if (omitted(part)) continue;
      const lead = element('p');
      if (part.localName === 'a') {
        const link = safeLink(part);
        if (link) { inline(part, link); lead.append(link); }
      } else inline(part, lead);
      if (lead.textContent.trim()) body.append(lead);
    }
  }
  collect(root, body);
  if (!count) {
    for (const line of root.innerText.split(/\n+/).slice(0, 180)) {
      if (!line.trim() || line.trim() === headline) continue;
      const p = element('p');
      p.textContent = line;
      body.append(p);
    }
  }
  article.append(body);
  return {article, heading, body};
}
