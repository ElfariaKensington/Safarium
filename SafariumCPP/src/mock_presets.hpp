#pragma once

namespace safarium {
// Original article preset content from MockBrowserEngine.swift.
inline constexpr const char* mockPresets = R"MOCK_PAGES([
  {
    "urlString": "https://gemini.google.com",
    "title": "Gemini",
    "heroTitle": "Deep Midnight Navy Surface",
    "heroSubtitle": "Scroll down to watch the Liquid Glass toolbar adapt live as the top 3pt surface transitions from deep navy (#0B1026) into softer slate.",
    "heroHeight": 400.0,
    "gradient": "vertical",
    "heroColors": [
      [
        0.043,
        0.063,
        0.149,
        1.0
      ],
      [
        0.09,
        0.13,
        0.27,
        1.0
      ]
    ],
    "heroTextLight": true,
    "bodyBackground": [
      0.96,
      0.97,
      0.99,
      1.0
    ],
    "bodyTextColor": [
      0.09,
      0.11,
      0.16,
      1.0
    ],
    "cardBackground": [
      1,
      1,
      1,
      1
    ],
    "accentColor": [
      0.3,
      0.56,
      1.0,
      1.0
    ],
    "sections": [
      [
        "True Pixel Top-Edge Sampling",
        "Safarium samples a 3pt strip from the top of the rendered engine surface—never <meta name=\"theme-color\">—so scrolling from this deep navy header into the light body smoothly flips toolbar tint and icon contrast with hysteresis.",
        "Adaptive Chrome"
      ],
      [
        "Native macOS 27 Liquid Glass",
        "Toolbar clusters use real NSGlassEffectView(effectIsInteractive = true) inside NSGlassEffectContainerView with NSBackgroundExtensionView extending the page behind the 52pt titlebar.",
        "AppKit 27.3"
      ],
      [
        "HDR Active Tab Luminous Highlight",
        "The active unified tab pill applies linearExposure > 1.0 via NSColor + CALayer.preferredDynamicRange(.constrainedHigh) and an EDR CAMetalLayer specular rim scaled to your display's headroom.",
        "XDR / EDR"
      ]
    ],
    "quickLinks": [
      [
        "Apple (White)",
        "https://apple.com"
      ],
      [
        "YouTube (Red)",
        "https://youtube.com"
      ],
      [
        "Stripe (Gradient)",
        "https://stripe.com"
      ],
      [
        "Hacker News (Cream)",
        "https://news.ycombinator.com"
      ],
      [
        "Start Page",
        "safarium://start"
      ]
    ]
  },
  {
    "urlString": "https://apple.com",
    "title": "Apple",
    "heroTitle": "Pure White Editorial Canvas",
    "heroSubtitle": "High-luminance white top surface (#FFFFFF) triggers crisp dark toolbar glyphs, subtle translucent glass frost, and HDR white active tab illumination.",
    "heroHeight": 360.0,
    "gradient": "vertical",
    "heroColors": [
      [
        1,
        1,
        1,
        1
      ]
    ],
    "heroTextLight": false,
    "bodyBackground": [
      0.96,
      0.96,
      0.97,
      1.0
    ],
    "bodyTextColor": [
      0.11,
      0.11,
      0.12,
      1.0
    ],
    "cardBackground": [
      1,
      1,
      1,
      1
    ],
    "accentColor": [
      0.0,
      0.44,
      0.89,
      1.0
    ],
    "sections": [
      [
        "MacBook Pro — XDR Display",
        "Extended Dynamic Range headroom up to 16x lets active Safari 27 tabs lift gently above SDR paper white without harsh glare.",
        "Hardware"
      ],
      [
        "Zero-Flicker Hysteresis",
        "Relative luminance uses a 0.42 / 0.52 hysteresis band so scrolling across product imagery never causes toolbar icons to strobe.",
        "Contrast"
      ],
      [
        "Background Extension Bleed",
        "Page content extends seamlessly behind the 52pt toolbar and collapsible 260pt sidebar using macOS 27 NSBackgroundExtensionView.",
        "Layout"
      ]
    ],
    "quickLinks": [
      [
        "Gemini (Navy)",
        "https://gemini.google.com"
      ],
      [
        "YouTube (Red)",
        "https://youtube.com"
      ],
      [
        "Stripe (Gradient)",
        "https://stripe.com"
      ],
      [
        "Hacker News (Cream)",
        "https://news.ycombinator.com"
      ],
      [
        "Start Page",
        "safarium://start"
      ]
    ]
  },
  {
    "urlString": "https://youtube.com",
    "title": "YouTube",
    "heroTitle": "Vibrant Crimson Red Hero",
    "heroSubtitle": "Saturated crimson (#CC1116) tints the Liquid Glass toolbar red with crisp white icons. Scroll down into the dark theater feed (#0F0F12) to see smooth tint interpolation!",
    "heroHeight": 380.0,
    "gradient": "vertical",
    "heroColors": [
      [
        0.8,
        0.06,
        0.09,
        1.0
      ],
      [
        0.55,
        0.03,
        0.07,
        1.0
      ]
    ],
    "heroTextLight": true,
    "bodyBackground": [
      0.06,
      0.06,
      0.07,
      1.0
    ],
    "bodyTextColor": [
      0.94,
      0.94,
      0.96,
      1.0
    ],
    "cardBackground": [
      0.12,
      0.12,
      0.14,
      1.0
    ],
    "accentColor": [
      1.0,
      0.22,
      0.25,
      1.0
    ],
    "sections": [
      [
        "4K HDR Playback Pipeline",
        "Built for real Chromium chrome/ runtime integration with native hardware decode and zero anti-bot flags.",
        "Media"
      ],
      [
        "Scroll-Driven Surface Shift",
        "As the crimson masthead scrolls past y = 380pt, the top 3pt sampler reads the dark theater canvas and cross-fades the toolbar tint smoothly.",
        "Live Sample"
      ],
      [
        "Compact Unified Pill",
        "36pt capsule height, 18pt corner radius, and 38x38pt interactive glass controls matching measured macOS 27.3 Safari metrics.",
        "1:1 Metrics"
      ]
    ],
    "quickLinks": [
      [
        "Gemini (Navy)",
        "https://gemini.google.com"
      ],
      [
        "Apple (White)",
        "https://apple.com"
      ],
      [
        "Stripe (Gradient)",
        "https://stripe.com"
      ],
      [
        "Hacker News (Cream)",
        "https://news.ycombinator.com"
      ],
      [
        "Start Page",
        "safarium://start"
      ]
    ]
  },
  {
    "urlString": "https://stripe.com",
    "title": "Stripe",
    "heroTitle": "Prismatic Gradient Masthead",
    "heroSubtitle": "Horizontal violet-to-cyan gradient (#5B35F5 -> #00C6FF) averages across the top 3pt strip and transitions cleanly to crisp white below the fold.",
    "heroHeight": 400.0,
    "gradient": "horizontal",
    "heroColors": [
      [
        0.36,
        0.21,
        0.96,
        1.0
      ],
      [
        0.0,
        0.78,
        1.0,
        1.0
      ]
    ],
    "heroTextLight": true,
    "bodyBackground": [
      1,
      1,
      1,
      1
    ],
    "bodyTextColor": [
      0.07,
      0.11,
      0.22,
      1.0
    ],
    "cardBackground": [
      0.96,
      0.97,
      0.99,
      1.0
    ],
    "accentColor": [
      0.39,
      0.36,
      1.0,
      1.0
    ],
    "sections": [
      [
        "Gradient Average Sampling",
        "Multi-column sampling across the 3pt top strip computes a balanced representative tint without oversaturating glass refraction.",
        "Sampling"
      ],
      [
        "Scroll Contrast Flip",
        "Scroll past this purple-cyan banner to watch toolbar buttons and URL text switch cleanly from light ink to dark ink.",
        "Hysteresis"
      ],
      [
        "Engine-Agnostic Architecture",
        "Swap MockBrowserEngine for ChromiumBrowserEngine with zero UI changes via BrowserEngine protocol.",
        "Modular"
      ]
    ],
    "quickLinks": [
      [
        "Gemini (Navy)",
        "https://gemini.google.com"
      ],
      [
        "Apple (White)",
        "https://apple.com"
      ],
      [
        "YouTube (Red)",
        "https://youtube.com"
      ],
      [
        "Hacker News (Cream)",
        "https://news.ycombinator.com"
      ],
      [
        "Start Page",
        "safarium://start"
      ]
    ]
  },
  {
    "urlString": "https://news.ycombinator.com",
    "title": "Hacker News",
    "heroTitle": "Warm Cream Editorial Surface",
    "heroSubtitle": "Warm parchment cream (#F6F6EF) with bright orange accents—testing subtle warm tinting over light glass with dark high-contrast icons.",
    "heroHeight": 330.0,
    "gradient": "vertical",
    "heroColors": [
      [
        0.965,
        0.965,
        0.937,
        1.0
      ]
    ],
    "heroTextLight": false,
    "bodyBackground": [
      0.965,
      0.965,
      0.937,
      1.0
    ],
    "bodyTextColor": [
      0.12,
      0.12,
      0.11,
      1.0
    ],
    "cardBackground": [
      0.99,
      0.99,
      0.97,
      1.0
    ],
    "accentColor": [
      1.0,
      0.4,
      0.0,
      1.0
    ],
    "sections": [
      [
        "1. Show HN: Safarium — macOS 27 Native AppKit Shell over Chromium",
        "428 points by safarium 2 hours ago | 137 comments",
        "Top Story"
      ],
      [
        "2. Measuring NSGlassEffectView & EDR Headroom on macOS 27.3",
        "312 points by inspector 4 hours ago | 89 comments",
        "Systems"
      ],
      [
        "3. Why Top-Edge Pixel Sampling Beats <meta theme-color>",
        "264 points by shellbuilder 5 hours ago | 112 comments",
        "Design"
      ]
    ],
    "quickLinks": [
      [
        "Gemini (Navy)",
        "https://gemini.google.com"
      ],
      [
        "Apple (White)",
        "https://apple.com"
      ],
      [
        "YouTube (Red)",
        "https://youtube.com"
      ],
      [
        "Stripe (Gradient)",
        "https://stripe.com"
      ],
      [
        "Start Page",
        "safarium://start"
      ]
    ]
  }
])MOCK_PAGES";
}
