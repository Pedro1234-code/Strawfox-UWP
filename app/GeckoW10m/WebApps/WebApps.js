
;// Standalone only. Generate a stored ZIP and sign the unsigned directory,
// block map and content types as in Desktop Mode's AppPackageRepackWriter.
(() => {
  const bytes = s => new TextEncoder().encode(s);
  const join = (...parts) => {
    const out = new Uint8Array(parts.reduce((n,p) => n+p.length, 0));
    let i = 0;
    for (const p of parts) { out.set(p,i); i += p.length; }
    return out;
  };
  const hash = async data => new Uint8Array(await crypto.subtle.digest("SHA-256", data));
  function base64(data) {
    let s = "";
    for (let i=0;i<data.length;i+=8192) s += String.fromCharCode(...data.subarray(i,i+8192));
    return btoa(s);
  }
  const hex = s => Uint8Array.from(s.match(/../g), x => parseInt(x,16));
  const u16 = n => [n&255,n>>>8&255];
  const u32 = n => [...u16(n),...u16(n>>>16)];
  const der = (tag,...parts) => {
    const data = join(...parts), n = data.length;
    const length = n<128 ? [n] : n<256 ? [129,n] : [130,n>>8,n&255];
    return join([tag],length,data);
  };
  const seq = (...p) => der(48,...p), set = (...p) => der(49,...p);
  const oid = s => der(6,hex(s)), oct = p => der(4,p);
  const alg = s => seq(oid(s),[5,0]), num = n => der(2,[n]);
  const ctx = (...p) => der(160,...p);
  const publisher = "Strawfox Web Apps";
  async function signPackage(digests) {
    const rsa = "2a864886f70d0101", ms = "2b0601040182370201";
    const digestAlg = alg("608648016503040201");
    const key = await crypto.subtle.generateKey({name:"RSASSA-PKCS1-v1_5",modulusLength:2048,
      publicExponent:new Uint8Array([1,0,1]),hash:"SHA-256"},false,["sign","verify"]);
    const sign = async b => new Uint8Array(await crypto.subtle.sign("RSASSA-PKCS1-v1_5",key.privateKey,b));
    const publicKey = new Uint8Array(await crypto.subtle.exportKey("spki",key.publicKey));
    const subject = seq(set(seq(oid("550403"),der(12,bytes(publisher)))));
    const serial = der(2,[1],crypto.getRandomValues(new Uint8Array(15)));
    const time = days => der(24,bytes(new Date(Date.now()+days*86400000).toISOString().slice(0,19).replace(/\D/g,"")+"Z"));
    const signatureAlg = alg(rsa+"0b");
    const tbs = seq(ctx(num(2)),serial,signatureAlg,subject,seq(time(-1),time(3650)),subject,publicKey,
      der(163,seq(seq(oid("551d0f"),[1,1,255],oct(der(3,[7,128]))),
        seq(oid("551d25"),oct(seq(oid("2b06010505070303")))),
        seq(oid("551d13"),[1,1,255],oct(seq())))));
    const cert = seq(tbs,signatureAlg,der(3,[0],await sign(tbs)));
    const sip = seq(der(2,[1,1,0,0]),oct(hex("4bdfc50a07cee24db76e23c839a09fd1")),
      num(0),num(0),num(0),num(0),num(0));
    const indirect = join(seq(oid(ms+"1e"),sip),seq(digestAlg,oct(digests)));
    const attrs = [
      seq(oid("2a864886f70d010903"),set(oid(ms+"04"))),
      seq(oid("2a864886f70d010904"),set(oct(await hash(indirect)))),
      seq(oid(ms+"0b"),set(seq(oid(ms+"15")))),
      seq(oid(ms+"0c"),set(seq()))
    ].sort((a,b) => a.length-b.length);
    const signer = seq(num(1),seq(subject,serial),digestAlg,ctx(...attrs),alg(rsa+"01"),oct(await sign(set(...attrs))));
    const signed = seq(num(1),set(digestAlg),seq(oid(ms+"04"),ctx(seq(indirect))),ctx(cert),set(signer));
    return {cert,signature:join(bytes("PKCX"),seq(oid("2a864886f70d010702"),ctx(signed)))};
  }

  function crc32(data) {
    let crc = -1;
    for (const b of data) {
      crc ^= b;
      for (let i=0;i<8;i++) crc = (crc>>>1) ^ ((crc&1) ? 0xedb88320 : 0);
    }
    return ~crc;
  }

  async function archive(files) {
    const chunks = [], records = [];
    let offset = 0;
    function add(name,data) {
      const path = bytes(name);
      const fields = join(u16(20),u16(2048),u16(0),u32(0x210000),u32(crc32(data)),
        u32(data.length),u32(data.length),u16(path.length),u16(0));
      const header = join(u32(0x04034b50),fields,path);
      records.push(join(u32(0x02014b50),u16(45),fields,new Uint8Array(10),u32(offset),path));
      chunks.push(header,data);
      offset += header.length+data.length;
      return header.length;
    }
    function directory() {
      const central = join(...records);
      const u64 = n => join(u32(n),u32(0));
      return join(central,u32(0x06064b50),u64(44),u16(45),u16(45),u64(0),
        u64(records.length),u64(records.length),u64(central.length),u64(offset),
        u32(0x07064b50),u32(0),u64(offset+central.length),u32(1),
        u32(0x06054b50),u32(0),u32(-1),u32(-1),u32(-1),u16(0));
    }
    let map = '<BlockMap xmlns="http://schemas.microsoft.com/appx/2010/blockmap" HashMethod="http://www.w3.org/2001/04/xmlenc#sha256">';
    for (const [name,data] of Object.entries(files)) {
      const lfh = add(name,data);
      map += '<File Name="'+name+'" Size="'+data.length+'" LfhSize="'+lfh+'">';
      for (let i=0;i<data.length;i+=65536)
        map += '<Block Hash="'+base64(await hash(data.subarray(i,i+65536)))+'"/>';
      map += '</File>';
    }
    const blocks = bytes(map+'</BlockMap>');
    const types = bytes('<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'+
      '<Default Extension="png" ContentType="image/png"/><Default Extension="exe" ContentType="application/octet-stream"/>'+
      '<Default Extension="txt" ContentType="text/plain"/><Default Extension="xml" ContentType="application/xml"/>'+
      '<Override PartName="/AppxBlockMap.xml" ContentType="application/vnd.ms-appx.blockmap+xml"/>'+
      '<Override PartName="/AppxManifest.xml" ContentType="application/vnd.ms-appx.manifest+xml"/>'+
      '<Override PartName="/AppxSignature.p7x" ContentType="application/vnd.ms-appx.signature"/></Types>');
    add("AppxBlockMap.xml",blocks);
    add("[Content_Types].xml",types);
    const {cert,signature} = await signPackage(join(bytes("APPXAXPC"),await hash(join(...chunks)),
      bytes("AXCD"),await hash(directory()),bytes("AXCT"),await hash(types),bytes("AXBM"),await hash(blocks)));
    add("AppxSignature.p7x",signature);
    return {package:base64(join(...chunks,directory())),certificate:base64(cert)};
  }
  function manifest(id,name) {
    const label = name.replaceAll("&","&amp;").replaceAll("<","&lt;").replaceAll('"',"&quot;");
    return bytes(`<Package xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
      xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
      xmlns:mp="http://schemas.microsoft.com/appx/2014/phone/manifest" IgnorableNamespaces="uap mp">
      <Identity Name="TripodFound.App.${id}" Publisher="CN=${publisher}" Version="1.0.0.0" ProcessorArchitecture="x64"/>
      <mp:PhoneIdentity PhoneProductId="${crypto.randomUUID()}" PhonePublisherId="00000000-0000-0000-0000-000000000000"/>
      <Properties><DisplayName>${label}</DisplayName><PublisherDisplayName>TripodFound</PublisherDisplayName><Logo>Store.png</Logo></Properties>
      <Dependencies><TargetDeviceFamily Name="Windows.Universal" MinVersion="10.0.26100.0" MaxVersionTested="10.0.26100.0"/>
      <PackageDependency Name="Microsoft.VCLibs.140.00" MinVersion="14.0.33519.0" Publisher="CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US"/></Dependencies>
      <Resources><Resource Language="en-US"/></Resources>
      <Applications><Application Id="App" Executable="Launcher.exe" EntryPoint="Strawfox.Launcher">
      <uap:VisualElements DisplayName="${label}" Description="Open in Strawfox" BackgroundColor="#181823"
        Square150x150Logo="Large.png" Square44x44Logo="Small.png"/>
      </Application></Applications></Package>`);
  }

  async function pickAppIcon() {
    const picker = Cc["@mozilla.org/filepicker;1"].createInstance(Ci.nsIFilePicker);
    picker.init(window.browsingContext,"Choose an app icon",Ci.nsIFilePicker.modeOpen);
    picker.appendFilter("Images","*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif;*.ico");
    const result = await new Promise(resolve => picker.open(resolve));
    if (result !== Ci.nsIFilePicker.returnOK) return null;

    const data = await IOUtils.read(picker.file.path);
    const url = URL.createObjectURL(new Blob([data]));
    try {
      const image = new Image();
      image.src = url;
      await image.decode();
      return renderIcons(image,"");
    } finally {
      URL.revokeObjectURL(url);
    }
  }

  async function icons(url,name) {
    const img = new Image();
    let ok = false;
    if (url && /^(?:data:image\/|moz-anno:favicon:|page-icon:)/i.test(url)) {
      img.src = url;
      try { await img.decode(); ok = true; } catch {}
    }
    return renderIcons(ok ? img : null,name);
  }

  // Build a palette from the actual icon. Split the largest color ranges
  // first, keeping fully transparent pixels separate from visible edges.
  async function indexedIcon(ctx,size) {
    const pixels = ctx.getImageData(0,0,size,size).data;
    const colors = new Map();
    const keys = new Uint32Array(size * size);
    for (let i=0; i<keys.length; ++i) {
      const p = i*4;
      const r = pixels[p], g = pixels[p+1], b = pixels[p+2], a = pixels[p+3];
      const key = a ? 1 + ((r>>3)<<15 | (g>>3)<<10 | (b>>3)<<5 | (a>>3)) : 0;
      keys[i] = key;
      let bin = colors.get(key);
      if (!bin) {
        bin = {sum:[0,0,0,0], count:0, index:0};
        colors.set(key,bin);
      }
      bin.count++;
      for (let c=0;c<4;c++) bin.sum[c] += pixels[p+c];
    }
    function group(bins) {
      const low = [255,255,255,255], high = [0,0,0,0];
      let count = 0;
      for (const bin of bins) {
        count += bin.count;
        for (let c=0;c<4;c++) {
          const value = bin.sum[c]/bin.count;
          low[c] = Math.min(low[c],value);
          high[c] = Math.max(high[c],value);
        }
      }
      const ranges = high.map((v,c)=>v-low[c]);
      const range = Math.max(...ranges);
      return {bins,count,channel:ranges.indexOf(range),score:range*Math.sqrt(count)};
    }
    const transparent = colors.get(0);
    const groups = transparent ? [group([transparent])] : [];
    const visible = Array.from(colors.values()).filter(bin=>bin!==transparent);
    if (visible.length) groups.push(group(visible));
    while (groups.length < 256) {
      const best = groups.reduce((a,b)=>a.score>b.score ? a : b);
      if (!best.score) break;
      const {bins,channel} = best;
      const mean = bins.reduce((total,bin)=>total+bin.sum[channel],0)/best.count;
      const left = [], right = [];
      for (const bin of bins) {
        (bin.sum[channel] < mean*bin.count ? left : right).push(bin);
      }
      if (!left.length || !right.length) break;
      groups[groups.indexOf(best)] = group(left);
      groups.push(group(right));
    }
    const palette = [], alpha = [];
    groups.forEach(({bins,count},index)=>{
      const sum = [0,0,0,0];
      for (const bin of bins) {
        bin.index = index;
        for (let c=0;c<4;c++) sum[c] += bin.sum[c];
      }
      const [r,g,b,a] = sum.map(v=>Math.round(v/count));
      palette.push(r,g,b);
      alpha.push(a);
    });
    const rows = new Uint8Array((size+1)*size);
    for (let y=0;y<size;y++) {
      for (let x=0;x<size;x++) {
        rows[y*(size+1)+1+x] = colors.get(keys[y*size+x]).index;
      }
    }
    const stream = new Blob([rows]).stream().pipeThrough(new CompressionStream("deflate"));
    const compressed = new Uint8Array(await new Response(stream).arrayBuffer());
    const be32 = n=>u32(n).reverse();
    function chunk(type,data) {
      const body = join(bytes(type),data);
      return join(be32(data.length),body,be32(crc32(body)));
    }
    return join(hex("89504e470d0a1a0a"),
      chunk("IHDR",join(be32(size),be32(size),[8,3,0,0,0])),
      chunk("PLTE",palette),chunk("tRNS",alpha),chunk("IDAT",compressed),chunk("IEND",[]));
  }

  async function renderIcons(img,name) {
    const files = {};
    // These packages have no resources.pri. Keep the manifest's literal PNG
    // paths and choose the largest usable resolution for each logo.
    const sourceSize = img ? Math.max(img.naturalWidth,img.naturalHeight) : 600;
    for (const [file,base] of [["Small.png",44],["Store.png",50],["Large.png",150]]) {
      const canvas = document.createElementNS("http://www.w3.org/1999/xhtml","canvas");
      const limit = 200 * 1024;
      let size = Math.max(base,Math.min(sourceSize,base*4));
      let low = base, high = size;
      while (true) {
        canvas.width = canvas.height = size;
        const ctx = canvas.getContext("2d");
        if (img) {
          const scale = size / sourceSize;
          const width = img.naturalWidth * scale;
          const height = img.naturalHeight * scale;
          ctx.imageSmoothingEnabled = true;
          ctx.imageSmoothingQuality = "high";
          ctx.drawImage(img,(size-width)/2,(size-height)/2,width,height);
        } else {
          ctx.fillStyle = "#5345bf";
          ctx.fillRect(0,0,size,size);
          ctx.fillStyle = "white";
          ctx.font = "bold "+Math.round(size*.55)+"px sans-serif";
          ctx.textAlign = "center";
          ctx.textBaseline = "middle";
          ctx.fillText(Array.from(name)[0],size/2,size/2);
        }
        const png = atob(canvas.toDataURL("image/png").split(",")[1]);
        let candidate;
        if (png.length <= limit) {
          candidate = Uint8Array.from(png,c=>c.charCodeAt(0));
        } else if (typeof CompressionStream === "function") {
          candidate = await indexedIcon(ctx,size);
        }
        if (candidate && candidate.length <= limit) {
          files[file] = candidate;
          low = size + 1;
        } else {
          high = size - 1;
        }
        if (low > high) break;
        size = Math.floor((low+high)/2);
      }
    }
    return files;
  }

  const send = obj => Services.obs.notifyObservers(null,"gecko-w10m-bridge",JSON.stringify(obj));
  let originForApp, family, packageRoot, localRoot, active, previous, request, readyTimer;
  const tabs = new Map();
  const toolbox = () => document.getElementById("navigator-toolbox");

  let banner;
  function leave(restoreTab = true) {
    if (!active) return;
    active = null;
    banner?.remove();
    toolbox().hidden = false;
    if (restoreTab && previous?.isConnected && !previous.closing) gBrowser.selectedTab = previous;
    previous = null;
  }

  async function activate(id) {
    if (!id) { leave(); return; }
    const parsed = new URL(id);
    if (parsed.protocol !== "https:" || parsed.username || parsed.password) return;
    const destination = parsed.href;
    if (!active) previous = gBrowser.selectedTab;
    let tab = tabs.get(destination);
    // Never hide the toolbar over a different site previously visited in this tab.
    if (!tab?.isConnected || tab.closing || tab.linkedBrowser.currentURI.prePath !== parsed.origin) {
      tab = gBrowser.addWebTab(destination,{
        triggeringPrincipal:Services.scriptSecurityManager.createNullPrincipal({})
      });
      tabs.set(destination,tab);
    }
    originForApp = parsed.origin;
    active = tab;
    gBrowser.selectedTab = tab;
    toolbox().hidden = true;
    tab.linkedBrowser.focus();
    banner?.remove();
    const label = banner = document.createElementNS("http://www.w3.org/1999/xhtml","div");
    label.style.cssText = "position:fixed;top:14px;left:50%;transform:translateX(-50%);background:#222;color:white;padding:10px 16px;border-radius:8px;z-index:2147483647;pointer-events:none";
    label.textContent = parsed.host + "  ·  Esc to return to Strawfox";
    document.documentElement.append(label);
    setTimeout(()=>label.remove(),3500);
  }

  function listen(subject,topic,data) {
    let msg;
    try { msg = JSON.parse(data); } catch { return; }
    if (msg.op === "webapp.ready") {
      family = msg.family;
      packageRoot = msg.packageRoot;
      localRoot = msg.localRoot;
      clearInterval(readyTimer);
    } else if (msg.op === "webapp.activate") {
      if (Services.wm.getMostRecentWindow("navigator:browser") !== window) return;
      activate(msg.app).catch(error => { leave(); console.error(error); });
    } else if (msg.op === "webapp.result" && request?.id === msg.app) {
      request.finish(msg.error,msg.cancelled);
    }
  }

  async function packageApp(site,name,exportOnly) {
    const destination = new URL(site.url);
    if (destination.protocol !== "https:" || destination.username || destination.password ||
        encodeURIComponent(site.url).length > 1900) throw Error("Use a shorter HTTPS address without credentials.");
    if (!family || request) throw Error("Strawfox is not ready. Try again.");
    const id = crypto.randomUUID().replaceAll("-","");
    // CurProcD points to browser/, while Launcher.bin ships at the package root.
    // Always refresh the local template before use, including after an app update.
    if (!packageRoot || !localRoot) throw Error("Web App storage is unavailable.");
    const directory = PathUtils.join(localRoot,"WebApps");
    const template = PathUtils.join(directory,"Launcher.bin");
    await IOUtils.makeDirectory(directory,{ignoreExisting:true});
    await IOUtils.copy(PathUtils.join(packageRoot,"Launcher.bin"),template,{noOverwrite:false});
    const launcher = await IOUtils.read(template);
    const payload = await archive({
      "AppxManifest.xml":manifest(id,name),"Launcher.exe":launcher,
      "Browser.txt":bytes(family),"Site.txt":bytes(site.url),...(site.customIcons ?? await icons(site.icon,name))
    });

    return new Promise((resolve,reject) => {
      const timer = exportOnly ? null : setTimeout(()=>request?.finish("Device Portal did not respond."),120000);
      request = {id,finish(error,cancelled) {
        if (timer !== null) clearTimeout(timer);
        request = null;
        if (error) reject(Error(error)); else resolve(!cancelled);
      }};
      try {
        if (exportOnly) {
          let fileName = name.replace(/[<>:"/\\|?*]/g,"_").replace(/[. ]+$/,"") || "WebApp";
          if (/^(con|prn|aux|nul|com\d|lpt\d)(\.|$)/i.test(fileName)) fileName = "_" + fileName;
          send({op:"webapp.export",app:id,name:fileName,package:payload.package});
        } else {
          send({op:"webapp.install",app:id,...payload});
        }
      } catch (error) {
        request.finish(error.message || "Web App request failed.");
      }
    });
  }

  window.addEventListener("load",()=>{
    if (PrivateBrowsingUtils.isWindowPrivate(window)) return;
    const anchor = document.getElementById("PanelUI-button");
    const xul = name => document.createXULElement(name);
    const html = name => document.createElementNS("http://www.w3.org/1999/xhtml",name);
    const button = xul("toolbarbutton");
    button.id = "strawfox-install-webapp";
    button.setAttribute("tooltiptext","Install site as app");
    button.setAttribute("aria-label","Install site as app");
    const svgNamespace = "http://www.w3.org/2000/svg";
    const icon = document.createElementNS(svgNamespace,"svg");
    icon.setAttribute("viewBox","0 0 16 16");
    icon.setAttribute("width","16");
    icon.setAttribute("height","16");
    icon.setAttribute("aria-hidden","true");
    icon.style.cssText = "margin:auto;pointer-events:none";
    const outline = document.createElementNS(svgNamespace,"path");
    outline.setAttribute("d","M8 3H2.5A1 1 0 0 0 1.5 4v8.5a1 1 0 0 0 1 1h11a1 1 0 0 0 1-1V8.5M2 6h6m4-4v5m-2.5-2.5h5");
    outline.setAttribute("fill","none");
    outline.setAttribute("stroke","currentColor");
    outline.setAttribute("stroke-width","1.5");
    outline.setAttribute("stroke-linecap","round");
    outline.setAttribute("stroke-linejoin","round");
    icon.append(outline);
    button.append(icon);
    button.setAttribute("class","toolbarbutton-1");
    button.setAttribute("removable","false");
    button.setAttribute("overflows","false");
    button.setAttribute("skipintoolbarset","true");
    button.style.minWidth = "32px";
    if (anchor) anchor.before(button);
    else document.getElementById("nav-bar").append(button);
    const panel = xul("panel");
    panel.setAttribute("type","arrow");
    panel.setAttribute("role","dialog");
    const box = html("div");
    box.style.cssText = "display:grid;gap:12px;padding:18px;width:320px;color:inherit;font:menu";
    const title = html("strong"), origin = html("div"), input = html("input"), status = html("div");
    title.textContent = "Install app";
    title.style.fontSize = "17px";
    origin.style.overflowWrap = status.style.overflowWrap = "anywhere";
    input.maxLength = 60;
    input.setAttribute("aria-label","App name");
    input.style.cssText = "padding:8px;width:100%;box-sizing:border-box";
    status.setAttribute("role","status");
    const row = html("div"), cancel = html("button"), submit = html("button");
    row.style.cssText = "display:flex;justify-content:flex-end;gap:8px";
    cancel.textContent = "Cancel";
    submit.textContent = "Install";
    submit.className = "primary";
    const exportButton = html("button");
    exportButton.textContent = "export APPX";
    row.style.flexWrap = "wrap";
    row.append(cancel,exportButton,submit);
    const chooseIcon = html("button");
    chooseIcon.textContent = "Use custom image as App Icon";
    const preview = html("img");
    preview.width = preview.height = 44;
    preview.alt = "Custom app icon";
    preview.style.justifySelf = "center";
    preview.hidden = true;
    box.append(title,origin,input,preview,chooseIcon,status,row);
    panel.append(box);
    document.getElementById("mainPopupSet").append(panel);
    let site, busy = false, picking = false;
    chooseIcon.onclick = async ()=>{
      if (!site || busy || picking) return;
      const target = site;
      picking = true;
      panel.hidePopup();
      try {
        const icon = await pickAppIcon();
        if (icon && site === target) {
          target.customIcons = icon;
          preview.src = "data:image/png;base64," + base64(icon["Large.png"]);
          preview.hidden = false;
          status.textContent = "Uses Xbox Device Portal on localhost.";
        }
      } catch (error) {
        status.textContent = "Could not open this image. Choose another image.";
        console.error(error);
      } finally {
        picking = false;
        if (!window.closed && site === target && !active) {
          panel.openPopup(button,"bottomright topright");
        }
      }
    };
    button.addEventListener("command",()=>{
      if (picking) return;
      if (!busy) {
        preview.hidden = true;
        preview.removeAttribute("src");
        const b = gBrowser.selectedBrowser;
        cancel.textContent = "Cancel";
        exportButton.hidden = submit.hidden = false;
        const eligible = b.currentURI?.schemeIs("https");
        chooseIcon.hidden = input.hidden = exportButton.disabled = submit.disabled = !eligible;
        if (!eligible) {
          site = null;
          origin.textContent = "";
          status.textContent = "Open an HTTPS site to install it as an app.";
          panel.openPopup(button,"bottomright topright");
          return;
        }
        site = {url:b.currentURI.spec,icon:gBrowser.getIcon() || "page-icon:"+b.currentURI.spec};
        origin.textContent = b.currentURI.prePath;
        input.value = (b.contentTitle || b.currentURI.host).slice(0,60);
        status.textContent = "Uses Xbox Device Portal on localhost.";
      }
      panel.openPopup(button,"bottomright topright");
    });
    panel.addEventListener("popupshown",()=>{if (!site) cancel.focus(); else {input.focus(); input.select();}});
    cancel.onclick = ()=>panel.hidePopup();
    input.onkeydown = e=>{if (e.key==="Enter") submit.click();};
    submit.onclick = () => runAction(false);
    exportButton.onclick = () => runAction(true);
    async function runAction(exportOnly) {
      if (!site || busy) return;
      const name = input.value.trim();
      if (!name || /[|\x00-\x1f]/.test(name) || /^ms-resource:/i.test(name)) {
        status.textContent = "Enter a valid app name.";
        return;
      }
      busy = exportButton.disabled = chooseIcon.disabled = submit.disabled = input.disabled = cancel.disabled = true;
      status.textContent = exportOnly ? "Preparing signed APPX…" : "Installing…";
      if (exportOnly) {
        picking = true;
        panel.hidePopup();
      }
      try {
        if (!await packageApp(site,name,exportOnly)) {
          status.textContent = "Export cancelled.";
          return;
        }
        site = null;
        chooseIcon.hidden = input.hidden = exportButton.hidden = submit.hidden = true;
        cancel.textContent = "Close";
        status.textContent = exportOnly ? "APPX exported successfully" : "Installed successfully";
      } catch (error) {
        status.textContent = error.message;
      } finally {
        busy = exportButton.disabled = chooseIcon.disabled = submit.disabled = input.disabled = cancel.disabled = false;
        if (exportOnly) {
          picking = false;
          if (!window.closed && !active) panel.openPopup(button,"bottomright topright");
        }
        if (!site) cancel.focus();
      }
    }
    const progress = {onLocationChange(browser,webProgress,req,uri) {
      if (!webProgress?.isTopLevel || browser !== gBrowser.selectedBrowser) return;
      if (picking) site = null;
      if (!busy) panel.hidePopup();
      if (active && uri?.spec !== "about:blank" && uri?.prePath !== originForApp) {
        leave(false);
      }
    }};
    gBrowser.addTabsProgressListener(progress);
    gBrowser.tabContainer.addEventListener("TabSelect",()=>{
      if (picking) site = null;
      if (!busy) panel.hidePopup();
      if (active && active !== gBrowser.selectedTab) leave(false);
    });
    gBrowser.tabContainer.addEventListener("TabClose",event=>{
      for (const [key,tab] of tabs) {
        if (event.target === tab) tabs.delete(key);
      }
      if (event.target === previous) previous = null;
      if (event.target === active) leave(false);
    });
    window.addEventListener("keydown",event=>{
      if (active && event.key==="Escape" && !document.fullscreenElement) leave();
    });
    // The content menu can be created lazily on the first right-click.
    window.addEventListener("popupshowing",event=>{
      const menu = event.target;
      if (menu.id !== "contentAreaContextMenu") return;
      const inApp = active && active === gBrowser.selectedTab;
      let exit = menu.querySelector("#strawfox-exit-webapp");
      if (!exit && inApp) {
        exit = xul("menuitem");
        exit.id = "strawfox-exit-webapp";
        exit.setAttribute("label","Exit to Strawfox");
        exit.addEventListener("command",()=>leave());
        menu.append(exit);
      }
      if (exit) exit.hidden = !inApp;
    });
    Services.obs.addObserver(listen,"gecko-w10m-bridge-reply");
    const ready = ()=>send({op:"webapp.ready"});
    // On a cold launch wait until Firefox finishes selecting the startup tab.
    window.delayedStartupPromise.then(()=>{
      if (window.closed) return;
      readyTimer = setInterval(ready,500);
      ready();
    });
    window.addEventListener("unload",()=>{
      clearInterval(readyTimer);
      Services.obs.removeObserver(listen,"gecko-w10m-bridge-reply");
      gBrowser.removeTabsProgressListener(progress);
    },{once:true});
  },{once:true});
})();
