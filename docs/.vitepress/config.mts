import { readFileSync } from 'node:fs'
import { dirname, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { defineConfig } from 'vitepress'

const configDir = dirname(fileURLToPath(import.meta.url))
const docsDir = resolve(configDir, '..')
const repoDir = resolve(docsDir, '..')
const versionFile = resolve(
  repoDir,
  'openwrt/target/v861/v861-regoggles/busybox-init-base-files/etc/regoggles_version'
)

let firmwareVersion = 'dev'
try {
  const match = readFileSync(versionFile, 'utf8').match(/^REGOOGLES_VERSION=(.+)$/m)
  if (match) firmwareVersion = match[1].trim()
} catch {
  // The public docs can still be previewed when the firmware file is absent.
}

const currentVersion = process.env.DOCS_VERSION || `v${firmwareVersion}`
const versionsConfig = JSON.parse(
  readFileSync(resolve(docsDir, 'versions.json'), 'utf8')
)
const versions = versionsConfig.versions ?? []
const versionItems =
  versions.length > 0
    ? versions.map((version: { label: string; path: string }) => ({
        text: version.label,
        link: version.path
      }))
    : [{ text: currentVersion, link: '/' }]

const apiObjects = [
  { text: 'regoggles.system', link: '/api/objects/system' },
  { text: 'regoggles.auth', link: '/api/objects/auth' },
  { text: 'regoggles.network.wifi', link: '/api/objects/network-wifi' },
  { text: 'regoggles.camera', link: '/api/objects/camera' },
  { text: 'regoggles.capture', link: '/api/objects/capture' },
  { text: 'regoggles.audio', link: '/api/objects/audio' },
  { text: 'regoggles.sensor', link: '/api/objects/sensor' },
  { text: 'regoggles.tof', link: '/api/objects/tof' },
  { text: 'regoggles.files', link: '/api/objects/files' },
  { text: 'regoggles.ota', link: '/api/objects/ota' },
  { text: 'regoggles.bt', link: '/api/objects/bt' },
  { text: 'regoggles.input', link: '/api/objects/input' },
  { text: 'regoggles.io', link: '/api/objects/io' },
  { text: 'regoggles.discovery', link: '/api/objects/discovery' },
  { text: 'regoggles.log', link: '/api/objects/log' },
  { text: 'regoggles.api', link: '/api/objects/api' }
]

export default defineConfig({
  lang: 'en-US',
  title: 'reGoggles Docs',
  description:
    'Documentation for the reGoggles multimodal capture platform and V861 firmware overlay.',
  cleanUrls: true,
  base: process.env.DOCS_BASE || '/',
  markdown: {
    config(md) {
      md.renderer.rules.table_open = () =>
        '<div class="tbl"><table tabindex="0">\n'
      md.renderer.rules.table_close = () => '</table></div>\n'
    }
  },
  themeConfig: {
    siteTitle: 'reGoggles Docs',
    nav: [
      { text: 'Start', link: '/start/overview', activeMatch: '^/start/' },
      { text: 'Guides', link: '/guides/', activeMatch: '^/guides/' },
      { text: 'API', link: '/api/', activeMatch: '^/api/' },
      {
        text: 'Development',
        link: '/development/',
        activeMatch: '^/development/'
      },
      {
        text: 'Integrations',
        link: '/integrations/',
        activeMatch: '^/integrations/'
      },
      { text: 'Reference', link: '/reference/', activeMatch: '^/reference/' },
      {
        text: `Version: ${currentVersion}`,
        items: versionItems
      },
      {
        text: 'Project',
        items: [
          { text: 'Roadmap', link: '/project/roadmap' },
          { text: 'Community', link: '/project/community' },
          { text: 'License', link: '/project/license' },
          { text: 'Security', link: '/project/security' },
          { text: 'Releases', link: '/project/release-notes' },
          { text: 'FAQ', link: '/project/faq' }
        ]
      }
    ],
    sidebar: {
      '/start/': [
        {
          text: 'Orientation',
          items: [
            { text: 'Overview', link: '/start/overview' },
            { text: 'Hardware', link: '/start/hardware' },
            { text: 'Quick start', link: '/start/quick-start' }
          ]
        },
        {
          text: 'Core model',
          items: [
            { text: 'Control', link: '/start/control-model' },
            { text: 'Capture', link: '/start/capture-sessions' }
          ]
        },
        {
          text: 'Build and boot',
          items: [
            {
              text: 'Build',
              link: '/start/build-from-source'
            },
            {
              text: 'Flash',
              link: '/start/flash-and-first-boot'
            }
          ]
        }
      ],
      '/guides/': [
        {
          text: 'Guides',
          items: [{ text: 'Overview', link: '/guides/' }]
        },
        {
          text: 'Capture and sensors',
          items: [
            { text: 'Camera', link: '/guides/camera' },
            { text: 'Audio', link: '/guides/audio' },
            { text: 'IMU', link: '/guides/imu' },
            { text: 'ToF', link: '/guides/tof' }
          ]
        },
        {
          text: 'Data and device',
          items: [
            {
              text: 'Files',
              link: '/guides/files-and-export'
            },
            {
              text: 'Connectivity',
              link: '/guides/network-and-bluetooth'
            },
            {
              text: 'Updates',
              link: '/guides/ota-and-recovery'
            },
            { text: 'Diagnostics', link: '/guides/diagnostics' }
          ]
        }
      ],
      '/api/': [
        {
          text: 'API reference',
          items: [
            { text: 'API', link: '/api/' },
            { text: 'Conventions', link: '/api/conventions' },
            { text: 'Auth', link: '/api/authentication' },
            { text: 'Errors', link: '/api/errors' },
            { text: 'Events', link: '/api/events' },
            { text: 'BLE', link: '/api/ble-protocol' }
          ]
        },
        {
          text: 'Objects',
          items: apiObjects
        }
      ],
      '/development/': [
        {
          text: 'Architecture',
          items: [
            { text: 'Overview', link: '/development/' },
            { text: 'Architecture', link: '/development/architecture' },
            {
              text: 'Services',
              link: '/development/services-and-ipc'
            },
            {
              text: 'Concurrency',
              link: '/development/concurrency-and-ownership'
            },
            { text: 'Media', link: '/development/media-pipeline' }
          ]
        },
        {
          text: 'Build and contribute',
          items: [
            {
              text: 'Repository',
              link: '/development/repository-layout'
            },
            {
              text: 'SDK overlay',
              link: '/development/tina-sdk-overlay'
            },
            { text: 'Build system', link: '/development/build-system' },
            { text: 'Testing', link: '/development/testing' },
            { text: 'Debugging', link: '/development/debugging' },
            { text: 'Contributing', link: '/development/contributing' },
            {
              text: 'Docs versions',
              link: '/development/documentation-versioning'
            }
          ]
        }
      ],
      '/integrations/': [
        {
          text: 'Integrations',
          items: [
            { text: 'Overview', link: '/integrations/' },
            { text: 'Python SDK', link: '/integrations/python-sdk' },
            { text: 'BLE client', link: '/integrations/ble-client' },
            { text: 'ROS 2', link: '/integrations/ros2' },
            { text: 'MCP', link: '/integrations/mcp' },
            { text: 'Examples', link: '/integrations/examples' }
          ]
        }
      ],
      '/reference/': [
        {
          text: 'Reference',
          items: [{ text: 'Overview', link: '/reference/' }]
        },
        {
          text: 'Data formats',
          items: [
            {
              text: 'session.json',
              link: '/reference/formats/session-json'
            },
            { text: '.rgimu', link: '/reference/formats/rgimu' },
            { text: '.rgtof', link: '/reference/formats/rgtof' },
            {
              text: 'Media formats',
              link: '/reference/formats/media'
            }
          ]
        },
        {
          text: 'Hardware',
          items: [
            { text: 'Platform', link: '/reference/hardware/platform' },
            {
              text: 'Expansion modules',
              link: '/reference/hardware/expansion-modules'
            },
            {
              text: 'Expansion',
              link: '/reference/hardware/expansion-io'
            },
            {
              text: 'Bundle',
              link: '/reference/hardware/firmware-bundle'
            }
          ]
        },
        {
          text: 'Project reference',
          items: [
            { text: 'Glossary', link: '/reference/glossary' },
            { text: 'Versioning', link: '/reference/versioning' },
            {
              text: 'Notices',
              link: '/reference/third-party-notices'
            }
          ]
        }
      ],
      '/project/': [
        {
          text: 'Project',
          items: [
            { text: 'Roadmap', link: '/project/roadmap' },
            { text: 'Community', link: '/project/community' },
            { text: 'License', link: '/project/license' },
            { text: 'Security', link: '/project/security' },
            { text: 'Releases', link: '/project/release-notes' },
            { text: 'FAQ', link: '/project/faq' }
          ]
        }
      ]
    },
    outline: { level: [2, 3] },
    search: { provider: 'local' },
    footer: {
      message: 'reGoggles firmware overlay documentation',
      copyright: '© reGoggles contributors'
    }
  }
})
