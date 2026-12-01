(() => {
  "use strict";
  const root = document.documentElement;
  const themeButton = document.getElementById("themeBtn");
  const themeMeta = document.querySelector('meta[name="theme-color"]');
  const year = document.getElementById("year");
  const progress = document.getElementById("progressBar");

  function readTheme() {
    try { return localStorage.getItem("portfolio-theme") || root.dataset.theme || "light"; }
    catch (_) { return root.dataset.theme || "light"; }
  }
  function applyTheme(theme) {
    const safeTheme = theme === "dark" ? "dark" : "light";
    root.dataset.theme = safeTheme;
    try { localStorage.setItem("portfolio-theme", safeTheme); } catch (_) {}
    if (themeButton) {
      themeButton.innerHTML = safeTheme === "dark" ? '<i class="fa-regular fa-sun"></i>' : '<i class="fa-regular fa-moon"></i>';
      themeButton.setAttribute("aria-label", safeTheme === "dark" ? "Switch to light theme" : "Switch to dark theme");
      themeButton.title = safeTheme === "dark" ? "Switch to light theme" : "Switch to dark theme";
    }
    if (themeMeta) themeMeta.content = safeTheme === "dark" ? "#09080b" : "#fffaf6";
  }
  applyTheme(readTheme());
  themeButton?.addEventListener("click", () => applyTheme(root.dataset.theme === "dark" ? "light" : "dark"));
  if (year) year.textContent = String(new Date().getFullYear());
  function updateProgress() {
    if (!progress) return;
    const maxScroll = document.documentElement.scrollHeight - window.innerHeight;
    const percent = maxScroll > 0 ? Math.min(100, Math.max(0, window.scrollY / maxScroll * 100)) : 0;
    progress.style.width = `${percent}%`;
  }
  window.addEventListener("scroll", updateProgress, { passive: true });
  window.addEventListener("resize", updateProgress);
  updateProgress();
})();
