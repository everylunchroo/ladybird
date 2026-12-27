// A content script of the page's world that runs at document_start, which shares its globals with the page and gets
// nothing of the extension.
document.documentElement.dataset.order += "main-start ";
window.mainWorldGlobal = "set by the main world";
window.mainWorldSaw = `browser ${typeof browser}, chrome ${typeof globalThis.chrome}, isolated global ${typeof isolatedGlobal}`;
// A page has no chrome object in the browser that this extension is built for, so a script like this one may bring a
// stand-in of its own where it finds none.
if (location.search === "?own-chrome" && typeof globalThis.chrome === "undefined") globalThis.chrome = { ownChrome: true };
