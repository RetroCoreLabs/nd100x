# Mermaid Diagram Color Standards - ND100X

Accessibility-focused color standardization for all Mermaid diagrams in the ND100X project.
Compliant with **WCAG 2.1 Level AA** (European Accessibility Act 2025).

> Adapted from the [NDInsight Mermaid Color Standards](https://github.com/HackerCorpLabs/NDInsight/blob/main/MERMAID_COLOR_STANDARDS.md) and tailored for ND100X emulator documentation.

---

## Core Color Palette

The contrast column is the text on the fill, calculated with the WCAG formula. The minimum is 4.5:1.
The borders are light, so that the dark boxes stand out on a dark page. Amber has a dark orange border.

Do not use pale fills. Older diagrams in this repository still have pale fills, or the lighter blue, teal,
green and red used before. Change them when you work on such a diagram.

### Primary Colors

| Color | Fill | Stroke | Text | Contrast | Use Case |
|-------|------|--------|------|----------|----------|
| Sky Blue | `#1565C0` | `#90CAF9` | `#fff` | 5.75:1 | Hardware, WASM module, I/O ports |
| Teal | `#006978` | `#80DEEA` | `#fff` | 6.38:1 | Processing, JS modules, data flow |
| Red | `#C62828` | `#EF9A9A` | `#fff` | 5.62:1 | Critical paths, interrupts, errors |
| Green | `#2E7D32` | `#A5D6A7` | `#fff` | 5.13:1 | Output, terminal, success states |
| Amber | `#FFB300` | `#E65100` | `#000` | 11.70:1 | Active states, user actions, warnings |

### Extended Palette

| Color | Fill | Stroke | Text | Contrast | Use Case |
|-------|------|--------|------|----------|----------|
| Indigo | `#303F9F` | `#9FA8DA` | `#fff` | 8.98:1 | Symbol resolution, address maps |
| Magenta | `#AD1457` | `#F48FB1` | `#fff` | 6.97:1 | Code generation, build pipeline |
| Purple | `#7B1FA2` | `#CE93D8` | `#fff` | 8.20:1 | SINTRAN, OS inspection, special |

---

## Semantic Color Assignment

### ND100X Emulator Components

| Component | Color | Rationale |
|-----------|-------|-----------|
| WASM binary / C code | Sky Blue | Hardware/system layer |
| JavaScript modules | Teal | Processing/translation layer |
| Terminal / output | Green | User-visible output |
| Debugger | Amber | Active investigation |
| SINTRAN inspectors | Purple | OS-specific special tooling |
| Error states | Red | Critical/interrupt |
| User actions | Amber | Interactive elements |

### Architecture Diagrams

- **WASM Module** (nd100wasm.js, .wasm binary): Sky Blue
- **JS Modules** (emulation.js, toolbar.js, etc.): Teal
- **Terminal** (xterm.js, terminal output): Green
- **Debugger** (debugger.js, disassembly.js, breakpoints.js): Amber
- **SINTRAN** (sintran*.js, OS detection, inspectors): Purple
- **CPU Core** (cpu.c, cpu_types.h): Sky Blue
- **Devices** (console, floppy, SMD): Green

### State & Flow Indicators

| State | Color | Fill Code |
|-------|-------|-----------|
| Running / Active | Green | `#2E7D32` |
| Paused / Breakpoint | Amber | `#FFB300` |
| Stopped / Error | Red | `#C62828` |
| Data transfer | Teal | `#006978` |
| Idle / Unknown | Grey | `#455A64` (border `#B0BEC5`, white text, 7.24:1) |

---

## Mermaid Syntax

### Class-Based Styling (Recommended)

```mermaid
%%{init: {'theme': 'base'}}%%
flowchart LR
    A[WASM Binary] --> B[JS Modules]
    B --> C[Terminal Output]
    B --> D[Debugger]
    B --> E[SINTRAN]

    classDef wasm fill:#1565C0,stroke:#90CAF9,stroke-width:2px,color:#fff
    classDef jsmod fill:#006978,stroke:#80DEEA,stroke-width:2px,color:#fff
    classDef terminal fill:#2E7D32,stroke:#A5D6A7,stroke-width:2px,color:#fff
    classDef debugger fill:#FFB300,stroke:#E65100,stroke-width:2px,color:#000
    classDef sintran fill:#7B1FA2,stroke:#CE93D8,stroke-width:2px,color:#fff

    class A wasm
    class B jsmod
    class C terminal
    class D debugger
    class E sintran
```

### Inline Style (when classDef is impractical)

```
style A fill:#1565C0,stroke:#90CAF9,stroke-width:2px,color:#fff
style B fill:#006978,stroke:#80DEEA,stroke-width:2px,color:#fff
```

---

## Copy-Paste classDef Blocks

```
classDef wasm fill:#1565C0,stroke:#90CAF9,stroke-width:2px,color:#fff
classDef jsmod fill:#006978,stroke:#80DEEA,stroke-width:2px,color:#fff
classDef terminal fill:#2E7D32,stroke:#A5D6A7,stroke-width:2px,color:#fff
classDef debugger fill:#FFB300,stroke:#E65100,stroke-width:2px,color:#000
classDef sintran fill:#7B1FA2,stroke:#CE93D8,stroke-width:2px,color:#fff
classDef error fill:#C62828,stroke:#EF9A9A,stroke-width:2px,color:#fff
classDef symbol fill:#303F9F,stroke:#9FA8DA,stroke-width:2px,color:#fff
classDef build fill:#AD1457,stroke:#F48FB1,stroke-width:2px,color:#fff
```

---

## VS Code Mermaid Compatibility

### Prohibited in Node Labels

| Pattern | Problem | Fix |
|---------|---------|-----|
| Hyphens | `[ND-100 CPU]` breaks parser | `[ND100 CPU]` |
| Slashes | `[I/O Proxy]` breaks parser | `[IO Proxy]` |
| Colons | `[Type: Memory]` breaks parser | `[Type Memory]` |
| HTML tags | `<br/>` in labels | Use line breaks with `<br>` only in init config |
| Parentheses in subgraph | `subgraph "Memory (5MPM)"` | `subgraph Memory 5MPM` |

### Required

- Quote arrow labels with special characters: `-->|"Label text"|`
- Use alphanumeric + spaces only in node labels
- Test in VS Code preview (Ctrl+Shift+V) before committing

---

## Colorblind Accessibility

### Safe Combinations

| Pair | Safe for |
|------|----------|
| Blue + Red | Deuteranopia, Protanopia |
| Blue + Green | Deuteranopia, Protanopia |
| Purple + Orange | Deuteranopia, Protanopia |
| Red + Blue | Tritanopia |
| Green + Purple | Tritanopia |

### Avoid Adjacent

| Pair | Problematic for |
|------|-----------------|
| Red + Green | Deuteranopia, Protanopia |
| Red + Amber | Deuteranopia, Protanopia |
| Blue + Cyan | Tritanopia |
| Amber + Green | Tritanopia |

### Best Practice

Never rely on color alone for critical distinctions. Combine with:
- Text labels inside nodes
- Different node shapes (rectangle vs diamond vs circle)
- Dashed vs solid line styles

---

## Testing & Compliance

### Contrast Testing Tools

- [WebAIM Contrast Checker](https://webaim.org/resources/contrastchecker/)
- Firefox DevTools (Accessibility pane)
- Chrome DevTools (Elements > Accessibility)

### Test Against Backgrounds

| Background | Hex | Context |
|------------|-----|---------|
| White | `#FFFFFF` | Print, light themes |
| Light gray | `#F5F5F5` | GitHub light mode |
| Dark | `#0D1117` | GitHub dark mode |

### Pre-Commit Checklist

1. All text meets 4.5:1 contrast minimum against its fill color
2. No hyphens, slashes, or special characters in node labels
3. Tested rendering in VS Code preview and GitHub
4. Colorblind-safe: no red-green adjacency without labels
5. Color assignments match the semantic table above

---

## Source & Standards

- **Based on**: Material Design Color Palette (Google)
- **Compliance**: WCAG 2.1 Level AA (4.5:1 minimum contrast)
- **Parent reference**: [NDInsight MERMAID_COLOR_STANDARDS.md](https://github.com/HackerCorpLabs/NDInsight/blob/main/MERMAID_COLOR_STANDARDS.md)
- **Alternative palettes considered**: IBM Design Language, Tableau 10 colorblind-safe, Okabe-Ito
