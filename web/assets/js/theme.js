// Sets the stored theme before the first paint, so there is no flash.
try {
  const stored = localStorage.getItem("uplink-theme");
  if (stored === "light" || stored === "dark") document.documentElement.dataset.theme = stored;
} catch { /* no storage, no problem */ }
