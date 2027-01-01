#include "stdafx.h"
#include <RimeWithWeasel.h>
#include <P2cCandidateIndex.h>
#include <P2cComposition.h>
#include <MixedMode.h>
#include <MixedCandidates.h>
#include <RerankFilter.h>
#include <StringAlgorithm.hpp>
#include <WeaselConstants.h>
#include <WeaselStyleColor.h>
#include <WeaselUtility.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <array>
#include <vector>
#include <regex>
#include <rime_api.h>

namespace {

std::string TailUtf8Codepoints(const std::string& s, size_t max_cp) {
  if (s.empty() || max_cp == 0)
    return std::string();
  size_t cp = 0;
  size_t pos = s.size();
  while (pos > 0) {
    --pos;
    if ((static_cast<unsigned char>(s[pos]) & 0xC0) != 0x80) {
      ++cp;
      if (cp == max_cp)
        return s.substr(pos);
    }
  }
  return s;
}

std::string MixedKey(std::string raw) {
  for (char& c : raw)
    if (c >= 'A' && c <= 'Z')
      c += 'a' - 'A';
  return raw;
}

bool DarkPanel(const weasel::UIStyle& style) {
  const COLORREF color = style.back_color;
  if (!color)
    return IsUserDarkMode();
  return 299 * GetRValue(color) + 587 * GetGValue(color) +
             114 * GetBValue(color) < 128000;
}

void RenumberNumericLabels(std::vector<weasel::Text>& labels) {
  for (size_t i = 0; i < labels.size(); ++i) {
    const std::wstring& current = labels[i].str;
    if (!current.empty() &&
        current.find_first_not_of(L"0123456789") == std::wstring::npos) {
      labels[i].str = std::to_wstring((i + 1) % 10);
    }
  }
}

}  // namespace

#define TRANSPARENT_COLOR 0x00000000

using namespace weasel;

static RimeApi* rime_api;
WeaselSessionId _GenerateNewWeaselSessionId(SessionStatusMap sm, DWORD pid) {
  if (sm.empty())
    return (WeaselSessionId)(pid + 1);
  return (WeaselSessionId)(sm.rbegin()->first + 1);
}

int expand_ibus_modifier(int m) {
  return (m & 0xff) | ((m & 0xff00) << 16);
}

RimeWithWeaselHandler::RimeWithWeaselHandler(UI* ui)
    : m_ui(ui),
      m_active_session(0),
      m_disabled(true),
      m_current_dark_mode(false),
      m_global_ascii_mode(false),
      m_show_notifications_time(1200),
      _UpdateUICallback(NULL) {
  LOG(INFO) << "constructing RimeWithWeaselHandler";
  m_ui->InServer() = true;
  rime_api = rime_get_api();
  assert(rime_api);
  m_pid = GetCurrentProcessId();
  uint16_t msbit = 0;
  for (auto i = 31; i >= 0; i--) {
    if (m_pid & (1 << i)) {
      msbit = i;
      break;
    }
  }
  m_pid = (m_pid << (31 - msbit));
  LOG(INFO) << "setting up Rime traits";
  _Setup();
  LOG(INFO) << "RimeWithWeaselHandler constructed";
}

RimeWithWeaselHandler::~RimeWithWeaselHandler() {
  m_show_notifications.clear();
  m_session_status_map.clear();
  m_app_options.clear();
}

bool add_session = false;
void _UpdateUIStyle(RimeConfig* config, UI* ui, bool initialize);
bool _UpdateUIStyleColor(RimeConfig* config,
                         UIStyle& style,
                         const std::string& color = std::string());
void _LoadAppOptions(RimeConfig* config, AppOptionsByAppName& app_options);

void _RefreshTrayIcon(const RimeSessionId session_id,
                      const std::function<void()> _UpdateUICallback) {
  // Dangerous, don't touch
  static char app_name[256] = {0};
  auto ret = rime_api->get_property(session_id, "client_app", app_name,
                                    sizeof(app_name) - 1);
  if (!ret || u8tow(app_name) == std::wstring(L"explorer.exe"))
    boost::thread th([=]() {
      ::Sleep(100);
      if (_UpdateUICallback)
        _UpdateUICallback();
    });
  else if (_UpdateUICallback)
    _UpdateUICallback();
}

void RimeWithWeaselHandler::_Setup() {
  RIME_STRUCT(RimeTraits, weasel_traits);
  std::string shared_dir = wtou8(WeaselSharedDataPath().wstring());
  std::string user_dir = wtou8(WeaselUserDataPath().wstring());
  weasel_traits.shared_data_dir = shared_dir.c_str();
  weasel_traits.user_data_dir = user_dir.c_str();
  weasel_traits.prebuilt_data_dir = weasel_traits.shared_data_dir;
  std::string distribution_name = wtou8(get_weasel_ime_name());
  weasel_traits.distribution_name = distribution_name.c_str();
  weasel_traits.distribution_code_name = WEASEL_CODE_NAME;
  weasel_traits.distribution_version = WEASEL_PRODUCT_VERSION;
  weasel_traits.app_name = "rime.weasel";
  std::string log_dir = WeaselLogPath().u8string();
  weasel_traits.log_dir = log_dir.c_str();
  rime_api->setup(&weasel_traits);
  rime_api->set_notification_handler(&RimeWithWeaselHandler::OnNotify, this);
}

void RimeWithWeaselHandler::Initialize() {
  m_disabled = _IsDeployerRunning();
  if (m_disabled) {
    return;
  }

  LOG(INFO) << "Initializing la rime.";
  LOG(INFO) << "calling rime_api->initialize";
  rime_api->initialize(NULL);
  LOG(INFO) << "starting Rime maintenance";
  if (rime_api->start_maintenance(/*full_check = */ False)) {
    m_disabled = true;
    LOG(INFO) << "waiting for Rime maintenance";
    rime_api->join_maintenance_thread();
  }

  RimeConfig config = {NULL};
  if (rime_api->config_open("weasel", &config)) {
    if (m_ui) {
      _UpdateUIStyle(&config, m_ui, true);
      _UpdateShowNotifications(&config, true);
      m_current_dark_mode = IsUserDarkMode();
      if (m_current_dark_mode) {
        const int BUF_SIZE = 255;
        char buffer[BUF_SIZE + 1] = {0};
        if (rime_api->config_get_string(&config, "style/color_scheme_dark",
                                        buffer, BUF_SIZE)) {
          std::string color_name(buffer);
          _UpdateUIStyleColor(&config, m_ui->style(), color_name);
        }
      }
      m_base_style = m_ui->style();
      // Warm up UI resources with finalized style to avoid first-show latency.
      m_ui->Refresh();
      m_ui->Hide();
    }
    Bool global_ascii = false;
    if (rime_api->config_get_bool(&config, "global_ascii", &global_ascii))
      m_global_ascii_mode = !!global_ascii;
    if (!rime_api->config_get_int(&config, "show_notifications_time",
                                  &m_show_notifications_time))
      m_show_notifications_time = 1200;
    _LoadAppOptions(&config, m_app_options);
    _LoadP2cSettings(&config);
    rime_api->config_close(&config);
  } else {
    _LoadP2cSettings(nullptr);
  }
  m_last_schema_id.clear();
}

bool RimeWithWeaselHandler::OpenTrayEmojiPanel() {
  return !m_disabled && m_emoji.Open(0, DarkPanel(m_base_style));
}

void RimeWithWeaselHandler::Finalize() {
  m_emoji.Focus(0, false);
  m_active_session = 0;
  m_disabled = true;
  m_p2c.Stop();
  m_session_status_map.clear();
  LOG(INFO) << "Finalizing la rime.";
  rime_api->finalize();
}

DWORD RimeWithWeaselHandler::FindSession(WeaselSessionId ipc_id) {
  if (m_disabled)
    return 0;
  Bool found = rime_api->find_session(to_session_id(ipc_id));
  DLOG(INFO) << "Find session: session_id = " << to_session_id(ipc_id)
             << ", found = " << found;
  return found ? (ipc_id) : 0;
}

DWORD RimeWithWeaselHandler::AddSession(LPWSTR buffer, EatLine eat) {
  if (m_disabled) {
    DLOG(INFO) << "Trying to resume service.";
    EndMaintenance();
    if (m_disabled)
      return 0;
  }
  RimeSessionId session_id = (RimeSessionId)rime_api->create_session();
  if (m_global_ascii_mode) {
    for (const auto& pair : m_session_status_map) {
      if (pair.first) {
        rime_api->set_option(session_id, "ascii_mode",
                             !!pair.second.status.is_ascii_mode);
        break;
      }
    }
  }

  WeaselSessionId ipc_id =
      _GenerateNewWeaselSessionId(m_session_status_map, m_pid);
  DLOG(INFO) << "Add session: created session_id = " << session_id
             << ", ipc_id = " << ipc_id;
  SessionStatus& session_status = new_session_status(ipc_id);
  session_status.style = m_base_style;
  session_status.session_id = session_id;
  _ReadClientInfo(ipc_id, buffer);

  RIME_STRUCT(RimeStatus, status);
  if (rime_api->get_status(session_id, &status)) {
    std::string schema_id = status.schema_id;
    m_last_schema_id = schema_id;
    _LoadSchemaSpecificSettings(ipc_id, schema_id);
    _LoadAppInlinePreeditSet(ipc_id, true);
    _UpdateInlinePreeditStatus(ipc_id);
    _RefreshTrayIcon(session_id, _UpdateUICallback);
    session_status.status = status;
    session_status.__synced = false;
    rime_api->free_status(&status);
  }
  m_ui->style() = session_status.style;
  // show session's welcome message :-) if any
  if (eat) {
    _Respond(ipc_id, eat);
  }
  add_session = true;
  _UpdateUI(ipc_id);
  add_session = false;
  m_active_session = ipc_id;
  return ipc_id;
}

DWORD RimeWithWeaselHandler::RemoveSession(WeaselSessionId ipc_id) {
  m_emoji.Focus(ipc_id, false);
  if (m_ui)
    m_ui->Hide();
  if (m_disabled)
    return 0;
  DLOG(INFO) << "Remove session: session_id = " << to_session_id(ipc_id);
  // TODO: force committing? otherwise current composition would be lost
  _P2cClear(ipc_id);
  m_p2c_sessions.erase(ipc_id);
  rime_api->destroy_session(to_session_id(ipc_id));
  m_session_status_map.erase(ipc_id);
  m_active_session = 0;
  return 0;
}

void RimeWithWeaselHandler::UpdateColorTheme(BOOL darkMode) {
  RimeConfig config = {NULL};
  if (rime_api->config_open("weasel", &config)) {
    if (m_ui) {
      _UpdateUIStyle(&config, m_ui, true);
      m_current_dark_mode = darkMode;
      if (darkMode) {
        const int BUF_SIZE = 255;
        char buffer[BUF_SIZE + 1] = {0};
        if (rime_api->config_get_string(&config, "style/color_scheme_dark",
                                        buffer, BUF_SIZE)) {
          std::string color_name(buffer);
          _UpdateUIStyleColor(&config, m_ui->style(), color_name);
        }
      }
      m_base_style = m_ui->style();
    }
    rime_api->config_close(&config);
  }

  for (auto& pair : m_session_status_map) {
    RIME_STRUCT(RimeStatus, status);
    if (rime_api->get_status(to_session_id(pair.first), &status)) {
      _LoadSchemaSpecificSettings(pair.first, std::string(status.schema_id));
      _LoadAppInlinePreeditSet(pair.first, true);
      _UpdateInlinePreeditStatus(pair.first);
      pair.second.status = status;
      pair.second.__synced = false;
      rime_api->free_status(&status);
    }
  }
  m_ui->style() = get_session_status(m_active_session).style;
}

BOOL RimeWithWeaselHandler::ProcessKeyEvent(KeyEvent keyEvent,
                                            WeaselSessionId ipc_id,
                                            EatLine eat) {
  DLOG(INFO) << "Process key event: keycode = " << keyEvent.keycode
             << ", mask = " << keyEvent.mask << ", ipc_id = " << ipc_id;
  if (m_disabled)
    return FALSE;
  RimeSessionId session_id = to_session_id(ipc_id);

  if (!session_id)
    return FALSE;
  if (m_emoji.IsHotkey(keyEvent.keycode, keyEvent.mask)) {
    {
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      if (m_p2c_sessions[ipc_id].private_input)
        return FALSE;
    }
    std::wstring seed;
    if (auto input = rime_api->get_input(session_id))
      seed = u8tow(input);
    if (!m_emoji.Open(ipc_id, DarkPanel(get_session_status(ipc_id).style), seed))
      return FALSE;
    if (!seed.empty())
      rime_api->clear_composition(session_id);
    _P2cClear(ipc_id);
    _Respond(ipc_id, eat);
    _UpdateUI(ipc_id);
    return TRUE;
  }
  std::wstring emoji;
  if (m_emoji.Route(ipc_id, keyEvent.keycode, keyEvent.mask, emoji)) {
    if (!emoji.empty()) {
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      auto& state = m_p2c_sessions[ipc_id];
      if (!state.private_input)
        state.commit_text = std::move(emoji);
    }
    _Respond(ipc_id, eat);
    return TRUE;
  }

  if (m_mixed_identifiers) {
    int handled = _MixedLiteral(keyEvent, ipc_id, eat);
    if (handled >= 0)
      return handled;
  }
  // 模型候选已插入时，选候选的按键要先按视觉顺序映射
  if (_P2cSelectionKey(keyEvent, ipc_id)) {
    _P2cSchedule(ipc_id);
    _Respond(ipc_id, eat);
    _UpdateUI(ipc_id);
    m_active_session = ipc_id;
    return TRUE;
  }
  // 其余按键都会让输入变样，模型那条先撤下来，免得它跟屏幕上的候选对不上
  if (!(keyEvent.mask & ibus::Modifier::RELEASE_MASK))
    _P2cInvalidate(ipc_id);

  std::string raw_enter;
  if (m_p2c_learn_choices && !(keyEvent.mask & (ibus::RELEASE_MASK |
      ibus::CONTROL_MASK | ibus::ALT_MASK | ibus::SHIFT_MASK)) &&
      (keyEvent.keycode == ibus::Return || keyEvent.keycode == ibus::KP_Enter)) {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end() && !it->second.private_input &&
        m_p2c.NeedsCorrection(it->second.keys))
      raw_enter = it->second.keys;
  }
  Bool handled = rime_api->process_key(session_id, keyEvent.keycode,
                                       expand_ibus_modifier(keyEvent.mask));
  // vim_mode when keydown only
  if (!handled && !(keyEvent.mask & ibus::Modifier::RELEASE_MASK)) {
    bool isVimBackInCommandMode =
        (keyEvent.keycode == ibus::Keycode::Escape) ||
        ((keyEvent.mask & (1 << 2)) &&
         (keyEvent.keycode == ibus::Keycode::XK_c ||
          keyEvent.keycode == ibus::Keycode::XK_C ||
          keyEvent.keycode == ibus::Keycode::XK_bracketleft));
    if (isVimBackInCommandMode &&
        rime_api->get_option(session_id, "vim_mode") &&
        !rime_api->get_option(session_id, "ascii_mode")) {
      rime_api->set_option(session_id, "ascii_mode", True);
    }
  }
  _P2cSchedule(ipc_id);
  _Respond(ipc_id, eat, true, raw_enter);
  _UpdateUI(ipc_id);
  m_active_session = ipc_id;
  return (BOOL)handled;
}

void RimeWithWeaselHandler::CommitComposition(WeaselSessionId ipc_id) {
  DLOG(INFO) << "Commit composition: ipc_id = " << ipc_id;
  if (m_disabled)
    return;
  rime_api->commit_composition(to_session_id(ipc_id));
  _UpdateUI(ipc_id);
  m_active_session = ipc_id;
}

void RimeWithWeaselHandler::ClearComposition(WeaselSessionId ipc_id) {
  DLOG(INFO) << "Clear composition: ipc_id = " << ipc_id;
  if (m_disabled)
    return;
  _P2cClear(ipc_id);
  rime_api->clear_composition(to_session_id(ipc_id));
  _UpdateUI(ipc_id);
  m_active_session = ipc_id;
}

void RimeWithWeaselHandler::SelectCandidateOnCurrentPage(
    size_t index,
    WeaselSessionId ipc_id) {
  DLOG(INFO) << "select candidate on current page, ipc_id = " << ipc_id
             << ", index = " << index;
  if (m_disabled)
    return;
  if (_P2cSelectCandidate(index, ipc_id))
    return;
  rime_api->select_candidate_on_current_page(to_session_id(ipc_id), index);
}

bool RimeWithWeaselHandler::HighlightCandidateOnCurrentPage(
    size_t index,
    WeaselSessionId ipc_id,
    EatLine eat) {
  DLOG(INFO) << "highlight candidate on current page, ipc_id = " << ipc_id
             << ", index = " << index;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end() && it->second.active) {
      it->second.frozen = true;
      it->second.highlight = static_cast<int>(index);
      int mapped = -1;
      if (!it->second.visual_to_librime.empty()) {
        if (index < it->second.visual_to_librime.size())
          mapped = it->second.visual_to_librime[index];
      } else {
        mapped = weasel::P2cLibrimeIndex(
            static_cast<int>(index), it->second.generated_index);
      }
      index = mapped >= 0 && mapped < it->second.page_size
                  ? static_cast<size_t>(mapped) : 0;
    }
  }
  bool res = rime_api->highlight_candidate_on_current_page(
      to_session_id(ipc_id), index);
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  return res;
}

bool RimeWithWeaselHandler::ChangePage(bool backward,
                                       WeaselSessionId ipc_id,
                                       EatLine eat) {
  DLOG(INFO) << "change page, ipc_id = " << ipc_id
             << (backward ? "backward" : "foreward");
  _P2cInvalidate(ipc_id);
  bool res = rime_api->change_page(to_session_id(ipc_id), backward);
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  return res;
}

void RimeWithWeaselHandler::FocusIn(DWORD client_caps, WeaselSessionId ipc_id) {
  DLOG(INFO) << "Focus in: ipc_id = " << ipc_id
             << ", client_caps = " << client_caps;
  if (m_disabled)
    return;
  m_emoji.Focus(ipc_id, true);
  _UpdateUI(ipc_id);
  m_active_session = ipc_id;
}

void RimeWithWeaselHandler::FocusOut(DWORD param, WeaselSessionId ipc_id) {
  m_emoji.Focus(ipc_id, false);
  DLOG(INFO) << "Focus out: ipc_id = " << ipc_id;
  _P2cClear(ipc_id);
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end()) {
      it->second.literal = {};
      it->second.surrounding_before.clear();
      it->second.last_committed.clear();
    }
  }
  if (m_ui)
    m_ui->Hide();
  m_active_session = 0;
  if (!m_disabled && RIME_API_AVAILABLE(rime_api, cleanup_stale_sessions))
    rime_api->cleanup_stale_sessions();
}

void RimeWithWeaselHandler::UpdateInputPosition(RECT const& rc,
                                                WeaselSessionId ipc_id) {
  m_emoji.Anchor(ipc_id, rc);
  DLOG(INFO) << "Update input position: (" << rc.left << ", " << rc.top
             << "), ipc_id = " << ipc_id
             << ", m_active_session = " << m_active_session;
  if (m_ui)
    m_ui->UpdateInputPosition(rc);
  if (m_disabled)
    return;
  if (m_active_session != ipc_id) {
    _UpdateUI(ipc_id);
    m_active_session = ipc_id;
  }
}

std::string RimeWithWeaselHandler::m_message_type;
std::string RimeWithWeaselHandler::m_message_value;
std::string RimeWithWeaselHandler::m_message_label;
std::string RimeWithWeaselHandler::m_option_name;
std::mutex RimeWithWeaselHandler::m_notifier_mutex;

void RimeWithWeaselHandler::OnNotify(void* context_object,
                                     uintptr_t session_id,
                                     const char* message_type,
                                     const char* message_value) {
  // may be running in a thread when deploying rime
  RimeWithWeaselHandler* self =
      reinterpret_cast<RimeWithWeaselHandler*>(context_object);
  if (!self || !message_type || !message_value)
    return;
  std::lock_guard<std::mutex> lock(m_notifier_mutex);
  m_message_type = message_type;
  m_message_value = message_value;
  if (RIME_API_AVAILABLE(rime_api, get_state_label) &&
      !strcmp(message_type, "option")) {
    Bool state = message_value[0] != '!';
    const char* option_name = message_value + !state;
    m_option_name = option_name;
    const char* state_label =
        rime_api->get_state_label(session_id, option_name, state);
    if (state_label) {
      m_message_label = std::string(state_label);
    }
  }
}

void RimeWithWeaselHandler::_ReadClientInfo(WeaselSessionId ipc_id,
                                            LPWSTR buffer) {
  std::string app_name;
  // parse request text
  wbufferstream bs(buffer, WEASEL_IPC_BUFFER_LENGTH);
  std::wstring line;
  while (bs.good()) {
    std::getline(bs, line);
    if (!bs.good())
      break;
    // file ends
    if (line == L".")
      break;
    const std::wstring kClientAppKey = L"session.client_app=";
    if (starts_with(line, kClientAppKey)) {
      std::wstring lwr = line;
      to_lower(lwr);
      app_name = wtou8(lwr.substr(kClientAppKey.length()));
    }
  }
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  // set app specific options
  if (!app_name.empty()) {
    rime_api->set_property(session_id, "client_app", app_name.c_str());

    auto it = m_app_options.find(app_name);
    if (it != m_app_options.end()) {
      AppOptions& options(m_app_options[it->first]);
      for (const auto& pair : options) {
        DLOG(INFO) << "set app option: " << pair.first << " = " << pair.second;
        rime_api->set_option(session_id, pair.first.c_str(), Bool(pair.second));
      }
    }
  }
  // inline preedit
  bool inline_preedit = session_status.style.inline_preedit;
  rime_api->set_option(session_id, "inline_preedit", Bool(inline_preedit));
  // show soft cursor on weasel panel but not inline
  rime_api->set_option(session_id, "soft_cursor", Bool(!inline_preedit));
}

void RimeWithWeaselHandler::_GetCandidateInfo(CandidateInfo& cinfo,
                                              RimeContext& ctx) {
  cinfo.candies.resize(ctx.menu.num_candidates);
  cinfo.comments.resize(ctx.menu.num_candidates);
  cinfo.labels.resize(ctx.menu.num_candidates);
  for (int i = 0; i < ctx.menu.num_candidates; ++i) {
    cinfo.candies[i].str = escape_string(u8tow(ctx.menu.candidates[i].text));
    if (ctx.menu.candidates[i].comment) {
      cinfo.comments[i].str =
          escape_string(u8tow(ctx.menu.candidates[i].comment));
    }
    if (RIME_STRUCT_HAS_MEMBER(ctx, ctx.select_labels) && ctx.select_labels) {
      cinfo.labels[i].str = escape_string(u8tow(ctx.select_labels[i]));
    } else if (ctx.menu.select_keys) {
      cinfo.labels[i].str =
          escape_string(std::wstring(1, ctx.menu.select_keys[i]));
    } else {
      cinfo.labels[i].str = std::to_wstring((i + 1) % 10);
    }
  }
  cinfo.highlighted = ctx.menu.highlighted_candidate_index;
  cinfo.currentPage = ctx.menu.page_no;
  cinfo.is_last_page = ctx.menu.is_last_page;
}

void RimeWithWeaselHandler::StartMaintenance() {
  m_session_status_map.clear();
  Finalize();
  _UpdateUI(0);
}

void RimeWithWeaselHandler::EndMaintenance() {
  if (m_disabled) {
    Initialize();
    _UpdateUI(0);
  }
  m_session_status_map.clear();
}

void RimeWithWeaselHandler::SetOption(WeaselSessionId ipc_id,
                                      const std::string& opt,
                                      bool val) {
  // from no-session client, not actual typing session
  if (!ipc_id) {
    if (m_global_ascii_mode && opt == "ascii_mode") {
      for (auto& pair : m_session_status_map)
        rime_api->set_option(to_session_id(pair.first), "ascii_mode", val);
    } else {
      rime_api->set_option(to_session_id(m_active_session), opt.c_str(), val);
    }
  } else {
    rime_api->set_option(to_session_id(ipc_id), opt.c_str(), val);
  }
  // refresh UI (and tray icon) so the option change takes effect immediately,
  // e.g. when toggling ascii_mode from the TSF language bar
  _UpdateUI(ipc_id ? ipc_id : m_active_session);
}

void RimeWithWeaselHandler::OnUpdateUI(std::function<void()> const& cb) {
  _UpdateUICallback = cb;
}

bool RimeWithWeaselHandler::_IsDeployerRunning() {
  HANDLE hMutex = CreateMutex(NULL, TRUE, L"WeaselDeployerMutex");
  bool deployer_detected = hMutex && GetLastError() == ERROR_ALREADY_EXISTS;
  if (hMutex) {
    CloseHandle(hMutex);
  }
  return deployer_detected;
}

void RimeWithWeaselHandler::_UpdateUI(WeaselSessionId ipc_id) {
  // if m_ui nullptr, _UpdateUI meaningless
  if (!m_ui)
    return;

  Status& weasel_status = m_ui->status();
  Context weasel_context;

  RimeSessionId session_id = to_session_id(ipc_id);

  if (ipc_id == 0)
    weasel_status.disabled = m_disabled;

  _GetStatus(weasel_status, ipc_id, weasel_context);

  SessionStatus& session_status = get_session_status(ipc_id);
  if (rime_api->get_option(session_id, "inline_preedit"))
    session_status.style.client_caps |= INLINE_PREEDIT_CAPABLE;
  else
    session_status.style.client_caps &= ~INLINE_PREEDIT_CAPABLE;

  if (!_ShowMessage(weasel_context, weasel_status)) {
    m_ui->Hide();
    m_ui->Update(weasel_context, weasel_status);
  }

  _RefreshTrayIcon(session_id, _UpdateUICallback);

  {
    std::lock_guard<std::mutex> lock(m_notifier_mutex);
    m_message_type.clear();
    m_message_value.clear();
    m_message_label.clear();
    m_option_name.clear();
  }
}

void RimeWithWeaselHandler::_LoadSchemaSpecificSettings(
    WeaselSessionId ipc_id,
    const std::string& schema_id) {
  if (!m_ui)
    return;
  RimeConfig config;
  if (!rime_api->schema_open(schema_id.c_str(), &config))
    return;
  _UpdateShowNotifications(&config);
  m_ui->style() = m_base_style;
  _UpdateUIStyle(&config, m_ui, false);
  SessionStatus& session_status = get_session_status(ipc_id);
  session_status.style = m_ui->style();
  UIStyle& style = session_status.style;
  // load schema color style config
  const int BUF_SIZE = 255;
  char buffer[BUF_SIZE + 1] = {0};
  const auto update_color_scheme = [&]() {
    std::string color_name(buffer);
    RimeConfigIterator preset = {0};
    if (rime_api->config_begin_map(
            &preset, &config, ("preset_color_schemes/" + color_name).c_str())) {
      _UpdateUIStyleColor(&config, style, color_name);
      rime_api->config_end(&preset);
    } else {
      RimeConfig weaselconfig;
      if (rime_api->config_open("weasel", &weaselconfig)) {
        _UpdateUIStyleColor(&weaselconfig, style, color_name);
        rime_api->config_close(&weaselconfig);
      }
    }
  };
  const char* key =
      m_current_dark_mode ? "style/color_scheme_dark" : "style/color_scheme";
  if (rime_api->config_get_string(&config, key, buffer, BUF_SIZE))
    update_color_scheme();
  // load schema icon start
  {
    const auto load_icon = [](RimeConfig& config, const char* key1,
                              const char* key2) {
      const auto user_dir = WeaselUserDataPath();
      const auto shared_dir = WeaselSharedDataPath();
      const int BUF_SIZE = 255;
      char buffer[BUF_SIZE + 1] = {0};
      if (rime_api->config_get_string(&config, key1, buffer, BUF_SIZE) ||
          (key2 != NULL &&
           rime_api->config_get_string(&config, key2, buffer, BUF_SIZE))) {
        auto resource = u8tow(buffer);
        if (fs::is_regular_file(user_dir / resource))
          return (user_dir / resource).wstring();
        else if (fs::is_regular_file(shared_dir / resource))
          return (shared_dir / resource).wstring();
      }
      return std::wstring();
    };
    style.current_zhung_icon =
        load_icon(config, "schema/icon", "schema/zhung_icon");
    style.current_ascii_icon = load_icon(config, "schema/ascii_icon", NULL);
    style.current_full_icon = load_icon(config, "schema/full_icon", NULL);
    style.current_half_icon = load_icon(config, "schema/half_icon", NULL);
  }
  // load schema icon end
  rime_api->config_close(&config);
}

void RimeWithWeaselHandler::_LoadAppInlinePreeditSet(WeaselSessionId ipc_id,
                                                     bool ignore_app_name) {
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  static char _app_name[50];
  rime_api->get_property(session_id, "client_app", _app_name,
                         sizeof(_app_name) - 1);
  std::string app_name(_app_name);
  if (!ignore_app_name && m_last_app_name == app_name)
    return;
  m_last_app_name = app_name;
  bool inline_preedit = session_status.style.inline_preedit;
  bool found = false;
  if (!app_name.empty()) {
    auto it = m_app_options.find(app_name);
    if (it != m_app_options.end()) {
      AppOptions& options(m_app_options[it->first]);
      for (const auto& pair : options) {
        if (pair.first == "inline_preedit") {
          rime_api->set_option(session_id, pair.first.c_str(),
                               Bool(pair.second));
          session_status.style.inline_preedit = Bool(pair.second);
          found = true;
          break;
        }
      }
    }
  }
  if (!found) {
    session_status.style.inline_preedit = m_base_style.inline_preedit;
    // load from schema.
    RIME_STRUCT(RimeStatus, status);
    if (rime_api->get_status(session_id, &status)) {
      std::string schema_id = status.schema_id;
      RimeConfig config;
      if (rime_api->schema_open(schema_id.c_str(), &config)) {
        Bool value = False;
        if (rime_api->config_get_bool(&config, "style/inline_preedit",
                                      &value)) {
          session_status.style.inline_preedit = value;
        }
        rime_api->config_close(&config);
      }
      rime_api->free_status(&status);
    }
  }
  if (session_status.style.inline_preedit != inline_preedit)
    _UpdateInlinePreeditStatus(ipc_id);
}

bool RimeWithWeaselHandler::_ShowMessage(Context& ctx, Status& status) {
  std::lock_guard<std::mutex> lock(m_notifier_mutex);
  if (m_message_type.empty() || m_message_value.empty())
    return m_ui->IsCountingDown();
  // show as auxiliary string
  std::wstring& tips(ctx.aux.str);
  bool show_icon = false;
  if (m_message_type == "deploy") {
    if (m_message_value == "start")
      if (GetThreadUILanguage() == MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US))
        tips = L"Deploying RIME";
      else
        tips = L"正在部署 RIME";
    else if (m_message_value == "success")
      if (GetThreadUILanguage() == MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US))
        tips = L"Deployed";
      else
        tips = L"部署完成";
    else if (m_message_value == "failure") {
      if (GetThreadUILanguage() ==
          MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_TRADITIONAL))
        tips = L"有錯誤，請查看日誌 %TEMP%\\rime.weasel\\rime.weasel.*.INFO";
      else if (GetThreadUILanguage() ==
               MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED))
        tips = L"有错误，请查看日志 %TEMP%\\rime.weasel\\rime.weasel.*.INFO";
      else
        tips =
            L"There is an error, please check the logs "
            L"%TEMP%\\rime.weasel\\rime.weasel.*.INFO";
    }
  } else if (m_message_type == "schema") {
    tips = /*L"【" + */ status.schema_name /* + L"】"*/;
  } else if (m_message_type == "option") {
    status.type = SCHEMA;
    if (m_message_value == "!ascii_mode") {
      show_icon = true;
    } else if (m_message_value == "ascii_mode") {
      show_icon = true;
    } else
      tips = u8tow(m_message_label);

    if (m_message_value == "full_shape" || m_message_value == "!full_shape")
      status.type = FULL_SHAPE;
  }
  auto counter = m_ui->IsCountingDown();
  if (!show_icon && counter)
    return counter;
  auto foption = m_show_notifications.find(m_option_name);
  auto falways = m_show_notifications.find("always");
  if ((!add_session && (foption != m_show_notifications.end() ||
                        falways != m_show_notifications.end())) ||
      m_message_type == "deploy") {
    m_ui->Update(ctx, status);
    // For icon-only notifications, status/context may be unchanged and Update()
    // can early-return; force a refresh before showing timeout tip.
    m_ui->Refresh();
    if (m_show_notifications_time)
      m_ui->ShowWithTimeout(m_show_notifications_time);
    return true;
  } else {
    return m_ui->IsCountingDown();
  }
}
inline std::string _GetLabelText(const std::vector<Text>& labels,
                                 int id,
                                 const wchar_t* format) {
  wchar_t buffer[128];
  swprintf_s<128>(buffer, format, labels.at(id).str.c_str());
  return wtou8(std::wstring(buffer));
}

bool RimeWithWeaselHandler::_Respond(WeaselSessionId ipc_id,
                                    EatLine eat,
                                    bool include_commit,
                                    const std::string& raw_enter) {
  std::wstring body;
  body.reserve(4096);
  std::vector<const char*> actions;
  actions.reserve(8);

  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;

  // 模型选中的整句直接上屏：它多半根本不在 rime 的候选表里，走不了 select_candidate
  // FetchContext 那种"只是来取一遍 context"的请求不能顺手把待上屏的字取走
  std::wstring p2c_commit =
      include_commit ? _P2cTakeCommit(ipc_id) : std::wstring();
  RIME_STRUCT(RimeCommit, commit);
  if (!p2c_commit.empty()) {
    actions.push_back("commit");
    body.append(L"commit=").append(escape_string(p2c_commit)).append(L"\n");
  } else if (include_commit && rime_api->get_commit(session_id, &commit)) {
    actions.push_back("commit");
    if (commit.text && *commit.text) {
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      auto& session = m_p2c_sessions[ipc_id];
      // Only remember a verified verbatim commit, and only in memory.
      if (!session.private_input && !raw_enter.empty() && raw_enter == commit.text) {
        if (m_raw_exceptions.size() >= 256)
          m_raw_exceptions.clear();
        m_raw_exceptions.insert(raw_enter);
      }
      if (!session.has_surrounding)
        session.last_committed =
            TailUtf8Codepoints(session.last_committed + commit.text, 64);
    }
    std::wstring commit_text_w = escape_string(u8tow(commit.text));
    body.append(L"commit=").append(commit_text_w).append(L"\n");
    rime_api->free_commit(&commit);
  }

  bool is_composing = false;
  RIME_STRUCT(RimeStatus, status);
  static const std::wstring Bool_wstring[] = {L"0", L"1"};
  if (rime_api->get_status(session_id, &status)) {
    is_composing = !!status.is_composing;
    actions.push_back("status");
    body.append(L"status.ascii_mode=")
        .append(Bool_wstring[!!status.is_ascii_mode])
        .append(L"\n")
        .append(L"status.composing=")
        .append(Bool_wstring[!!status.is_composing])
        .append(L"\n")
        .append(L"status.disabled=")
        .append(Bool_wstring[!!status.is_disabled])
        .append(L"\n")
        .append(L"status.full_shape=")
        .append(Bool_wstring[!!status.is_full_shape])
        .append(L"\n")
        .append(L"status.schema_id=")
        .append(status.schema_id ? u8tow(status.schema_id) : std::wstring())
        .append(L"\n");
    if (m_global_ascii_mode &&
        (session_status.status.is_ascii_mode != status.is_ascii_mode)) {
      for (auto& pair : m_session_status_map) {
        if (pair.first != ipc_id)
          rime_api->set_option(to_session_id(pair.first), "ascii_mode",
                               !!status.is_ascii_mode);
      }
    }
    session_status.status = status;
    rime_api->free_status(&status);
  }

  RIME_STRUCT(RimeContext, ctx);
  if (rime_api->get_context(session_id, &ctx)) {
    bool has_candidates = ctx.menu.num_candidates > 0;
    CandidateInfo cinfo;
    if (has_candidates || (is_composing && m_p2c_enabled)) {
      _GetCandidateInfo(cinfo, ctx);
      _P2cInject(ipc_id, cinfo);
      has_candidates = !cinfo.candies.empty();
    }
    if (is_composing) {
      const auto& preedit = ctx.composition.preedit;
      const auto& start = ctx.composition.sel_start;
      const auto& end = ctx.composition.sel_end;
      const auto& cursor = ctx.composition.cursor_pos;
      static const auto u8towstring = [](const char* u8str, int len = 0) {
        return std::to_wstring(utf8towcslen(u8str, len));
      };
      actions.push_back("ctx");
      switch (session_status.style.preedit_type) {
        case UIStyle::PREVIEW: {
          if (ctx.commit_text_preview) {
            const char* first_utf8 = ctx.commit_text_preview;
            const size_t first_len = std::strlen(first_utf8);
            const std::wstring first_w = escape_string(u8tow(first_utf8));
            const std::wstring tmp = u8towstring(first_utf8, (int)first_len);
            body.append(L"ctx.preedit=")
                .append(first_w)
                .append(L"\n")
                .append(L"ctx.preedit.cursor=")
                .append(u8towstring(first_utf8, 0))
                .append(L",")
                .append(tmp)
                .append(L",")
                .append(tmp)
                .append(L"\n");
            break;
          }
          // no preview, fall back to composition
        }
        case UIStyle::COMPOSITION: {
          body.append(L"ctx.preedit=")
              .append(escape_string(u8tow(preedit)))
              .append(L"\n");
          if (start <= end) {
            body.append(L"ctx.preedit.cursor=")
                .append(u8towstring(preedit, start))
                .append(L",")
                .append(u8towstring(preedit, end))
                .append(L",")
                .append(u8towstring(preedit, cursor))
                .append(L"\n");
          }
          break;
        }
        case UIStyle::PREVIEW_ALL: {
          body.append(L"ctx.preedit=")
              .append(escape_string(u8tow(preedit)))
              .append(L"  [");
          auto label_valid = session_status.style.label_font_point > 0;
          auto comment_valid = session_status.style.comment_font_point > 0;
          const std::wstring mark_text_w =
              session_status.style.mark_text.empty()
                  ? std::wstring(L"*")
                  : session_status.style.mark_text;
          for (size_t i = 0; i < cinfo.candies.size(); ++i) {
            std::wstring label_w;
            if (label_valid) {
              wchar_t buf_lbl[128];
              swprintf_s<128>(buf_lbl,
                              session_status.style.label_text_format.c_str(),
                              cinfo.labels.at(i).str.c_str());
              label_w = std::wstring(buf_lbl);
            }
            std::wstring comment_w =
                comment_valid ? cinfo.comments.at(i).str : std::wstring();
            std::wstring prefix_w = (i != static_cast<size_t>(cinfo.highlighted))
                                        ? std::wstring()
                                        : mark_text_w;
            body.append(L" ")
                .append(prefix_w)
                .append(escape_string(label_w))
                .append(cinfo.candies[i].str)
                .append(L" ")
                .append(escape_string(comment_w));
          }
          body.append(L" ]\n");
          if (start <= end) {
            body.append(L"ctx.preedit.cursor=")
                .append(u8towstring(preedit, start))
                .append(L",")
                .append(u8towstring(preedit, end))
                .append(L",")
                .append(u8towstring(preedit, cursor))
                .append(L"\n");
          }
          break;
        }
      }
    }
    if (has_candidates) {
      std::wstringstream ss;
      boost::archive::text_woarchive oa(ss);

      oa << cinfo;

      auto s = ss.str();
      body.append(L"ctx.cand=").append(std::move(s)).append(L"\n");
    }
    rime_api->free_context(&ctx);
  }

  // configuration information
  actions.push_back("config");
  body.append(L"config.inline_preedit=")
      .append(std::to_wstring((int)session_status.style.inline_preedit))
      .append(L"\n");

  // style
  if (!session_status.__synced) {
    std::wstringstream ss;
    boost::archive::text_woarchive oa(ss);
    oa << session_status.style;

    actions.push_back("style");
    body.append(L"style=").append(ss.str()).append(L"\n");
    session_status.__synced = true;
  }

  // 告诉 TSF 候选还会变：模型正在算，等结果到了再来取一次
  actions.push_back("p2c");
  body.append(L"p2c.pending=")
      .append(_P2cWaiting(ipc_id) ? L"1" : L"0")
      .append(L"\n");

  // summarize: send header first to avoid vector head-insert cost
  std::wstring header;
  if (actions.empty()) {
    header = L"action=noop\n";
  } else {
    std::string actionList;
    actionList.reserve(64);
    for (size_t i = 0; i < actions.size(); ++i) {
      if (i > 0)
        actionList += ',';
      actionList += actions[i];
    }
    header = std::wstring(L"action=") + u8tow(actionList) + L"\n";
  }
  if (!eat(header))
    return false;

  body.append(L".\n");
  if (!eat(body))
    return false;

  return true;
}

// Blend foreground and background ARGB colors taking alpha into account.
// Returns an ABGR COLORREF with premultiplied alpha blended result.
static inline COLORREF blend_colors(COLORREF fcolor, COLORREF bcolor) {
  // Extract ARGB channels from both colors.
  BYTE fA = (fcolor >> 24) & 0xFF;
  BYTE fB = (fcolor >> 16) & 0xFF;
  BYTE fG = (fcolor >> 8) & 0xFF;
  BYTE fR = fcolor & 0xFF;
  BYTE bA = (bcolor >> 24) & 0xFF;
  BYTE bB = (bcolor >> 16) & 0xFF;
  BYTE bG = (bcolor >> 8) & 0xFF;
  BYTE bR = bcolor & 0xFF;
  // Convert alpha to [0,1]
  float fAlpha = fA / 255.0f;
  float bAlpha = bA / 255.0f;
  // Result alpha
  float retAlpha = fAlpha + (1 - fAlpha) * bAlpha;
  if (retAlpha <= 1e-6f) {
    // Fully transparent result — return background unchanged as fallback.
    return bcolor;
  }
  auto mix = [&](float fc, float bc) -> BYTE {
    return static_cast<BYTE>((fc * fAlpha + bc * bAlpha * (1 - fAlpha)) /
                             retAlpha);
  };
  BYTE retR = mix(fR, bR);
  BYTE retG = mix(fG, bG);
  BYTE retB = mix(fB, bB);
  BYTE outA = static_cast<BYTE>(retAlpha * 255.0f);
  return (static_cast<COLORREF>(outA) << 24) | (retB << 16) | (retG << 8) |
         retR;
}
// parse color value, with fallback value
static Bool _RimeGetColor(RimeConfig* config,
                          const std::string& key,
                          int& value,
                          const ColorFormat& fmt,
                          const unsigned int& fallback) {
  char color[256] = {0};
  if (!rime_api->config_get_string(config, key.c_str(), color, 256)) {
    value = fallback;
    return False;
  }
  unsigned int parsed = 0;
  if (!ParseColorValue(std::string(color), fmt, &parsed)) {
    value = fallback;
    return False;
  }
  value = static_cast<int>(parsed);
  return True;
}

template <typename T, size_t N>
using Array = std::array<std::pair<const char*, T>, N>;

// parset bool type configuration to T type value trueValue / falseValue
template <typename T>
void _RimeGetBool(RimeConfig* config,
                  const char* key,
                  bool cond,
                  T& value,
                  const T& trueValue = true,
                  const T& falseValue = false) {
  Bool tempb = False;
  if (rime_api->config_get_bool(config, key, &tempb) || cond)
    value = (!!tempb) ? trueValue : falseValue;
}
// parse string option to T type value, with fallback
template <typename T, size_t N>
void _RimeParseStringOptWithFallback(RimeConfig* config,
                                     const char* key,
                                     T& value,
                                     const Array<T, N>& arr,
                                     const T& fallback) {
  char str_buff[256] = {0};
  if (rime_api->config_get_string(config, key, str_buff, 255)) {
    for (size_t i = 0; i < N; ++i) {
      if (strcmp(arr[i].first, str_buff) == 0) {
        value = arr[i].second;
        return;
      }
    }
  }
  value = fallback;
}

template <typename T>
void _RimeGetIntStr(RimeConfig* config,
                    const char* key,
                    T& value,
                    const char* fb_key = nullptr,
                    const void* fb_value = nullptr,
                    const std::function<void(T&)>& func = nullptr) {
  if constexpr (std::is_same<T, int>::value) {
    if (!rime_api->config_get_int(config, key, &value) && fb_key != 0)
      rime_api->config_get_int(config, fb_key, &value);
  } else if constexpr (std::is_same<T, std::wstring>::value) {
    const int BUF_SIZE = 2047;
    char buffer[BUF_SIZE + 1] = {0};
    if (rime_api->config_get_string(config, key, buffer, BUF_SIZE) ||
        rime_api->config_get_string(config, fb_key, buffer, BUF_SIZE)) {
      value = u8tow(buffer);
    } else if (fb_value) {
      value = *(T*)fb_value;
    }
  }
  if (func)
    func(value);
}

// Helper to iterate a Rime map and invoke callback with key/path
static void ForEachRimeMap(
    RimeConfig* config,
    const std::string& path,
    const std::function<void(const char* key, const char* child_path)>& cb) {
  RimeConfigIterator iter;
  if (!rime_api->config_begin_map(&iter, config, path.c_str()))
    return;
  while (rime_api->config_next(&iter)) {
    cb(iter.key, iter.path);
  }
  rime_api->config_end(&iter);
}

// Helper to iterate a Rime list and invoke callback with item path
static void ForEachRimeList(
    RimeConfig* config,
    const std::string& path,
    const std::function<void(const char* item_path)>& cb) {
  RimeConfigIterator iter;
  if (!rime_api->config_begin_list(&iter, config, path.c_str()))
    return;
  while (rime_api->config_next(&iter)) {
    cb(iter.path);
  }
  rime_api->config_end(&iter);
}

void RimeWithWeaselHandler::_UpdateShowNotifications(RimeConfig* config,
                                                     bool initialize) {
  Bool show_notifications = true;
  if (initialize)
    m_show_notifications_base.clear();
  m_show_notifications.clear();

  if (rime_api->config_get_bool(config, "show_notifications",
                                &show_notifications)) {
    // config read as bool, for global all on or off
    if (show_notifications)
      m_show_notifications["always"] = true;
    if (initialize)
      m_show_notifications_base = m_show_notifications;
  } else {
    // read as list using helper
    ForEachRimeList(config, "show_notifications", [&](const char* item_path) {
      char buffer[256] = {0};
      if (rime_api->config_get_string(config, item_path, buffer, 256))
        m_show_notifications[std::string(buffer)] = true;
    });
    if (initialize)
      m_show_notifications_base = m_show_notifications;
    if (m_show_notifications.empty()) {
      // not configured, or incorrect type
      if (initialize)
        m_show_notifications_base["always"] = true;
      m_show_notifications = m_show_notifications_base;
    }
  }
}

// Load style parameters from `config` into `style`. When `initialize` is true,
// unset values are replaced with defaults; otherwise existing values are kept.
// A non-empty `color_scheme` selects that scheme instead of the active one.
void LoadWeaselUIStyle(RimeConfig* config,
                       UIStyle& style,
                       bool initialize,
                       const std::string& color_scheme) {
  if (!rime_api)
    rime_api = rime_get_api();
  if (!rime_api || !config)
    return;
  const std::function<void(std::wstring&)> rmspace = [](std::wstring& str) {
    str = std::regex_replace(str, std::wregex(L"\\s*(,|:|^|$)\\s*"), L"$1");
  };
  const std::function<void(int&)> _abs = [](int& value) { value = abs(value); };
  // get font faces
  _RimeGetIntStr(config, "style/font_face", style.font_face, 0, 0, rmspace);
  std::wstring* const pFallbackFontFace = initialize ? &style.font_face : NULL;
  _RimeGetIntStr(config, "style/label_font_face", style.label_font_face, 0,
                 pFallbackFontFace, rmspace);
  _RimeGetIntStr(config, "style/comment_font_face", style.comment_font_face, 0,
                 pFallbackFontFace, rmspace);
  // able to set label font/comment font empty, force fallback to font face.
  if (style.label_font_face.empty())
    style.label_font_face = style.font_face;
  if (style.comment_font_face.empty())
    style.comment_font_face = style.font_face;
  // get font points
  _RimeGetIntStr(config, "style/font_point", style.font_point);
  if (style.font_point <= 0)
    style.font_point = 12;
  _RimeGetIntStr(config, "style/label_font_point", style.label_font_point,
                 "style/font_point", 0, _abs);
  _RimeGetIntStr(config, "style/comment_font_point", style.comment_font_point,
                 "style/font_point", 0, _abs);
  _RimeGetIntStr(config, "style/candidate_abbreviate_length",
                 style.candidate_abbreviate_length, 0, 0, _abs);
  _RimeGetBool(config, "style/inline_preedit", initialize,
               style.inline_preedit);
  _RimeGetBool(config, "style/vertical_auto_reverse", initialize,
               style.vertical_auto_reverse);
  static constexpr Array<UIStyle::PreeditType, 3> _preeditArr = {
      {{"composition", UIStyle::COMPOSITION},
       {"preview", UIStyle::PREVIEW},
       {"preview_all", UIStyle::PREVIEW_ALL}}};
  _RimeParseStringOptWithFallback(config, "style/preedit_type",
                                  style.preedit_type, _preeditArr,
                                  style.preedit_type);
  static constexpr Array<UIStyle::AntiAliasMode, 5> _aliasModeArr = {
      {{"force_dword", UIStyle::FORCE_DWORD},
       {"cleartype", UIStyle::CLEARTYPE},
       {"grayscale", UIStyle::GRAYSCALE},
       {"aliased", UIStyle::ALIASED},
       {"default", UIStyle::DEFAULT}}};
  _RimeParseStringOptWithFallback(config, "style/antialias_mode",
                                  style.antialias_mode, _aliasModeArr,
                                  style.antialias_mode);
  static constexpr Array<UIStyle::HoverType, 3> _hoverTypeArr = {
      {{"none", UIStyle::HoverType::NONE},
       {"semi_hilite", UIStyle::HoverType::SEMI_HILITE},
       {"hilite", UIStyle::HoverType::HILITE}}};
  _RimeParseStringOptWithFallback(config, "style/hover_type", style.hover_type,
                                  _hoverTypeArr, style.hover_type);
  static constexpr Array<UIStyle::LayoutAlignType, 3> _alignType = {
      {{"top", UIStyle::ALIGN_TOP},
       {"center", UIStyle::ALIGN_CENTER},
       {"bottom", UIStyle::ALIGN_BOTTOM}}};
  _RimeParseStringOptWithFallback(config, "style/layout/align_type",
                                  style.align_type, _alignType,
                                  style.align_type);
  _RimeGetBool(config, "style/display_tray_icon", initialize,
               style.display_tray_icon);
  _RimeGetBool(config, "style/ascii_tip_follow_cursor", initialize,
               style.ascii_tip_follow_cursor);
  _RimeGetBool(config, "style/horizontal", initialize, style.layout_type,
               UIStyle::LAYOUT_HORIZONTAL, UIStyle::LAYOUT_VERTICAL);
  _RimeGetBool(config, "style/paging_on_scroll", initialize,
               style.paging_on_scroll);
  _RimeGetBool(config, "style/click_to_capture", initialize,
               style.click_to_capture, true, false);
  bool fullscreen = false;
  _RimeGetBool(config, "style/fullscreen", false, fullscreen);
  bool vertical_text = false;
  _RimeGetBool(config, "style/vertical_text", false, vertical_text);
  if (vertical_text) {
    if (fullscreen) {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
    } else {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT;
    }
  } else {
    if (fullscreen) {
      style.layout_type = (style.layout_type == UIStyle::LAYOUT_HORIZONTAL)
                              ? UIStyle::LAYOUT_HORIZONTAL_FULLSCREEN
                              : UIStyle::LAYOUT_VERTICAL_FULLSCREEN;
    }
  }
  _RimeGetBool(config, "style/vertical_text_left_to_right", false,
               style.vertical_text_left_to_right);
  _RimeGetBool(config, "style/vertical_text_with_wrap", false,
               style.vertical_text_with_wrap);
  _RimeGetBool(config, "style/vertical_right_to_left", initialize,
               style.vertical_right_to_left);
  static constexpr Array<bool, 2> _text_orientation = {
      {{"horizontal", false}, {"vertical", true}}};
  bool _text_orientation_bool = false;
  _RimeParseStringOptWithFallback(config, "style/text_orientation",
                                  _text_orientation_bool, _text_orientation,
                                  _text_orientation_bool);
  if (_text_orientation_bool) {
    if (fullscreen) {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
    } else {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT;
    }
  }
  _RimeGetIntStr(config, "style/label_format", style.label_text_format);
  _RimeGetIntStr(config, "style/mark_text", style.mark_text);
  _RimeGetIntStr(config, "style/layout/baseline", style.baseline, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/linespacing", style.linespacing, 0, 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/min_width", style.min_width, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/max_width", style.max_width, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/min_height", style.min_height, 0, 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/max_height", style.max_height, 0, 0,
                 _abs);
  // layout (alternative to style/horizontal)
  static constexpr Array<UIStyle::LayoutType, 6> _layoutArr = {
      {{"vertical", UIStyle::LAYOUT_VERTICAL},
       {"horizontal", UIStyle::LAYOUT_HORIZONTAL},
       {"vertical_text", UIStyle::LAYOUT_VERTICAL_TEXT},
       {"vertical+fullscreen", UIStyle::LAYOUT_VERTICAL_FULLSCREEN},
       {"horizontal+fullscreen", UIStyle::LAYOUT_HORIZONTAL_FULLSCREEN},
       {"vertical_text+fullscreen", UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN}}};
  _RimeParseStringOptWithFallback(config, "style/layout/type",
                                  style.layout_type, _layoutArr,
                                  style.layout_type);
  // Keep fullscreen vertical-text mode stable even when layout/type is also
  // set. Otherwise layout/type can override the earlier
  // fullscreen+vertical_text combination and cause unintended column wrapping
  // behavior.
  if (fullscreen && (vertical_text || _text_orientation_bool)) {
    style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
  }
  // disable max_width when full screen
  if (style.layout_type == UIStyle::LAYOUT_HORIZONTAL_FULLSCREEN ||
      style.layout_type == UIStyle::LAYOUT_VERTICAL_FULLSCREEN) {
    style.max_width = 0;
    style.inline_preedit = false;
  }
  _RimeGetIntStr(config, "style/layout/border", style.border,
                 "style/layout/border_width", 0, _abs);
  _RimeGetIntStr(config, "style/layout/margin_x", style.margin_x);
  _RimeGetIntStr(config, "style/layout/margin_y", style.margin_y);
  _RimeGetIntStr(config, "style/layout/spacing", style.spacing, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/candidate_spacing",
                 style.candidate_spacing, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/hilite_spacing", style.hilite_spacing, 0,
                 0, _abs);
  _RimeGetIntStr(config, "style/layout/hilite_padding_x",
                 style.hilite_padding_x, "style/layout/hilite_padding", 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/hilite_padding_y",
                 style.hilite_padding_y, "style/layout/hilite_padding", 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/shadow_radius", style.shadow_radius, 0,
                 0, _abs);
  _RimeGetIntStr(config, "style/layout/shadow_offset_x", style.shadow_offset_x);
  _RimeGetIntStr(config, "style/layout/shadow_offset_y", style.shadow_offset_y);
  // round_corner as alias of hilited_corner_radius
  _RimeGetIntStr(config, "style/layout/hilited_corner_radius",
                 style.round_corner, "style/layout/round_corner", 0, _abs);
  // corner_radius not set, fallback to round_corner
  _RimeGetIntStr(config, "style/layout/corner_radius", style.round_corner_ex,
                 "style/layout/round_corner", 0, _abs);
  // mark_bar_weight
  _RimeGetIntStr(config, "style/layout/mark_bar_weight", style.mark_bar_weight,
                 0, 0, _abs);
  // fix padding and spacing settings
  if (style.layout_type != UIStyle::LAYOUT_VERTICAL_TEXT) {
    // hilite_padding vs spacing
    // if hilite_padding over spacing, increase spacing
    style.spacing = max(style.spacing, style.hilite_padding_y * 2);
    // hilite_padding vs candidate_spacing
    if (style.layout_type == UIStyle::LAYOUT_VERTICAL_FULLSCREEN ||
        style.layout_type == UIStyle::LAYOUT_VERTICAL) {
      // vertical, if hilite_padding_y over candidate spacing,
      // increase candidate spacing
      style.candidate_spacing =
          max(style.candidate_spacing, style.hilite_padding_y * 2);
    } else {
      // horizontal, if hilite_padding_x over candidate
      // spacing, increase candidate spacing
      style.candidate_spacing =
          max(style.candidate_spacing, style.hilite_padding_x * 2);
    }
    // hilite_padding_x vs hilite_spacing
    if (!style.inline_preedit)
      style.hilite_spacing = max(style.hilite_spacing, style.hilite_padding_x);
  } else  // LAYOUT_VERTICAL_TEXT
  {
    // hilite_padding_x vs spacing
    // if hilite_padding over spacing, increase spacing
    style.spacing = max(style.spacing, style.hilite_padding_x * 2);
    // hilite_padding vs candidate_spacing
    // if hilite_padding_x over candidate
    // spacing, increase candidate spacing
    style.candidate_spacing =
        max(style.candidate_spacing, style.hilite_padding_x * 2);
    // vertical_text_with_wrap and hilite_padding_y over candidate_spacing
    if (style.vertical_text_with_wrap)
      style.candidate_spacing =
          max(style.candidate_spacing, style.hilite_padding_y * 2);
    // hilite_padding_y vs hilite_spacing
    if (!style.inline_preedit)
      style.hilite_spacing = max(style.hilite_spacing, style.hilite_padding_y);
  }
  if (style.layout_type == UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN) {
    style.max_height = 0;
  }
  // fix padding and margin settings
  int scale = style.margin_x < 0 ? -1 : 1;
  style.margin_x = scale * max(style.hilite_padding_x, abs(style.margin_x));
  scale = style.margin_y < 0 ? -1 : 1;
  style.margin_y = scale * max(style.hilite_padding_y, abs(style.margin_y));
  // get enhanced_position
  _RimeGetBool(config, "style/enhanced_position", initialize,
               style.enhanced_position, true, false);
  // get color scheme
  const int BUF_SIZE = 255;
  char buffer[BUF_SIZE + 1] = {0};
  if ((initialize && rime_api->config_get_string(config, "style/color_scheme",
                                                 buffer, BUF_SIZE)) ||
      !color_scheme.empty())
    _UpdateUIStyleColor(config, style, color_scheme);
}

static void _UpdateUIStyle(RimeConfig* config, UI* ui, bool initialize) {
  LoadWeaselUIStyle(config, ui->style(), initialize);
}
// load color configs to style, by "style/color_scheme" or specific scheme name
// "color" which is default empty
static bool _UpdateUIStyleColor(RimeConfig* config,
                                UIStyle& style,
                                const std::string& color) {
  if (!rime_api)
    rime_api = rime_get_api();
  if (!rime_api || !config)
    return false;
  const int BUF_SIZE = 255;
  char buffer[BUF_SIZE + 1] = {0};
  std::string color_mark = "style/color_scheme";
  // color scheme
  if (rime_api->config_get_string(config, color_mark.c_str(), buffer,
                                  BUF_SIZE) ||
      !color.empty()) {
    std::string prefix("preset_color_schemes/");
    prefix += (color.empty()) ? buffer : color;
    // define color format, default abgr if not set
    ColorFormat fmt = COLOR_ABGR;
    static constexpr Array<ColorFormat, 3> _colorFmt = {
        {{"argb", COLOR_ARGB}, {"rgba", COLOR_RGBA}, {"abgr", COLOR_ABGR}}};
    _RimeParseStringOptWithFallback(config, (prefix + "/color_format").c_str(),
                                    fmt, _colorFmt, COLOR_ABGR);
#define COLOR(key, value, fallback) \
  _RimeGetColor(config, (prefix + "/" + key), value, fmt, fallback)
    COLOR("back_color", style.back_color, 0xffffffff);
    COLOR("shadow_color", style.shadow_color, 0);
    COLOR("prevpage_color", style.prevpage_color, 0);
    COLOR("nextpage_color", style.nextpage_color, 0);
    COLOR("text_color", style.text_color, 0xff000000);
    COLOR("candidate_text_color", style.candidate_text_color, style.text_color);
    COLOR("candidate_back_color", style.candidate_back_color, 0);
    COLOR("border_color", style.border_color, style.text_color);
    COLOR("hilited_text_color", style.hilited_text_color, style.text_color);
    COLOR("hilited_back_color", style.hilited_back_color, style.back_color);
    COLOR("hilited_candidate_text_color", style.hilited_candidate_text_color,
          style.hilited_text_color);
    COLOR("hilited_candidate_back_color", style.hilited_candidate_back_color,
          style.hilited_back_color);
    COLOR("hilited_candidate_shadow_color",
          style.hilited_candidate_shadow_color, 0);
    COLOR("hilited_shadow_color", style.hilited_shadow_color, 0);
    COLOR("candidate_shadow_color", style.candidate_shadow_color, 0);
    COLOR("candidate_border_color", style.candidate_border_color, 0);
    COLOR("hilited_candidate_border_color",
          style.hilited_candidate_border_color, 0);
    COLOR("label_color", style.label_text_color,
          blend_colors(style.candidate_text_color, style.candidate_back_color));
    COLOR("hilited_label_color", style.hilited_label_text_color,
          blend_colors(style.hilited_candidate_text_color,
                       style.hilited_candidate_back_color));
    COLOR("comment_text_color", style.comment_text_color,
          style.label_text_color);
    COLOR("hilited_comment_text_color", style.hilited_comment_text_color,
          style.hilited_label_text_color);
    COLOR("hilited_mark_color", style.hilited_mark_color, 0);
#undef COLOR
    return true;
  }
  return false;
}
static void _LoadAppOptions(RimeConfig* config,
                            AppOptionsByAppName& app_options) {
  app_options.clear();
  ForEachRimeMap(
      config, "app_options", [&](const char* app_key, const char* app_path) {
        AppOptions& options(app_options[app_key]);
        ForEachRimeMap(
            config, app_path, [&](const char* opt_key, const char* opt_path) {
              Bool value = False;
              if (rime_api->config_get_bool(config, opt_path, &value)) {
                options[opt_key] = !!value;
              }
            });
      });
}

void RimeWithWeaselHandler::_GetStatus(Status& stat,
                                       WeaselSessionId ipc_id,
                                       Context& ctx) {
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  RIME_STRUCT(RimeStatus, status);
  if (rime_api->get_status(session_id, &status)) {
    std::string schema_id = "";
    if (status.schema_id)
      schema_id = status.schema_id;
    stat.schema_name = u8tow(status.schema_name);
    stat.schema_id = u8tow(status.schema_id);
    stat.ascii_mode = !!status.is_ascii_mode;
    stat.composing = !!status.is_composing;
    stat.disabled = !!status.is_disabled;
    stat.full_shape = !!status.is_full_shape;
    if (schema_id != m_last_schema_id) {
      session_status.__synced = false;
      m_last_schema_id = schema_id;
      if (schema_id != ".default") {  // don't load for schema select menu
        bool inline_preedit = session_status.style.inline_preedit;
        _LoadSchemaSpecificSettings(ipc_id, schema_id);
        _LoadAppInlinePreeditSet(ipc_id, true);
        if (session_status.style.inline_preedit != inline_preedit)
          // in case of inline_preedit set in schema
          _UpdateInlinePreeditStatus(ipc_id);
        // refresh icon after schema changed
        _RefreshTrayIcon(session_id, _UpdateUICallback);
        m_ui->style() = session_status.style;
        if (m_show_notifications.find("schema") != m_show_notifications.end() &&
            m_show_notifications_time > 0) {
          ctx.aux.str = stat.schema_name;
          m_ui->Update(ctx, stat);
          m_ui->ShowWithTimeout(m_show_notifications_time);
        }
      }
    }
    rime_api->free_status(&status);
  }
}

void RimeWithWeaselHandler::_GetContext(Context& weasel_context,
                                        RimeSessionId session_id,
                                        WeaselSessionId ipc_id) {
  RIME_STRUCT(RimeContext, ctx);
  if (rime_api->get_context(session_id, &ctx)) {
    if (ctx.composition.length > 0) {
      weasel_context.preedit.str = u8tow(ctx.composition.preedit);
      if (ctx.composition.sel_start < ctx.composition.sel_end) {
        TextAttribute attr;
        attr.type = HIGHLIGHTED;
        attr.range.start =
            utf8towcslen(ctx.composition.preedit, ctx.composition.sel_start);
        attr.range.end =
            utf8towcslen(ctx.composition.preedit, ctx.composition.sel_end);

        weasel_context.preedit.attributes.push_back(attr);
      }
    }
    if (ctx.menu.num_candidates || (ctx.composition.length && m_p2c_enabled)) {
      CandidateInfo& cinfo(weasel_context.cinfo);
      _GetCandidateInfo(cinfo, ctx);
      _P2cInject(ipc_id, cinfo);
    }
    rime_api->free_context(&ctx);
  }
}

void RimeWithWeaselHandler::_UpdateInlinePreeditStatus(WeaselSessionId ipc_id) {
  if (!m_ui)
    return;
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  // set inline_preedit option
  bool inline_preedit = session_status.style.inline_preedit;
  rime_api->set_option(session_id, "inline_preedit", Bool(inline_preedit));
  // show soft cursor on weasel panel but not inline
  rime_api->set_option(session_id, "soft_cursor", Bool(!inline_preedit));
}

// ---------------------------------------------------------------------------
// 含章·通变整句模型（P2C）
//
// 候选窗口画在 TSF 进程里，server 这边算出来的结果没法直接推过去，所以走的是：
//   server 在响应里带一个 p2c.pending=1 → TSF 起一个短定时器 → 定时器发
//   WEASEL_IPC_FETCH_CONTEXT → server 重发一次 context。
// 结果没到之前一切照旧，只是多一次请求。
// ---------------------------------------------------------------------------

void RimeWithWeaselHandler::_LoadP2cSettings(RimeConfig* config) {
  m_p2c_enabled = false;
  m_trigram_enabled = true;
  m_trigram_weight = 0.6;
  m_zhiyi_enabled = true;
  m_zhiyi_weight = 1.0;
  m_zhiyi_diagnostics = false;
  m_zhiyi_limit = 16;
  m_multi_limit = 12;
  if (config) {
    int limit;
    if (rime_api->config_get_int(config, "zhiyi/multi_candidate_limit", &limit))
      m_multi_limit = std::clamp(limit, 2, 32);
  }
  weasel::P2cEngine::Config cfg;

  auto flag = [&](const char* name, bool fallback) {
    Bool value;
    return config && rime_api->config_get_bool(config, name, &value)
               ? !!value : fallback;
  };
  auto number = [&](const char* name, int fallback, int low, int high) {
    int value;
    return config && rime_api->config_get_int(config, name, &value)
               ? std::clamp(value, low, high) : fallback;
  };
  weasel::WeaselEmojiPanel::Options panel;
  panel.enabled = flag("emoji_panel/enabled", true);
  panel.close = flag("emoji_panel/close_on_commit", true);
  panel.columns = number("emoji_panel/columns", 6, 3, 8);
  panel.limit = number("emoji_panel/max_recent", 36, 0, 36);
  panel.history = (WeaselUserDataPath() / L"emoji_recent.tsv").wstring();
  char option[80] = {};
  if (config && rime_api->config_get_string(config, "emoji_panel/hotkey", option, sizeof(option)))
    panel.hotkey = option;
  if (config && rime_api->config_get_string(config, "emoji_panel/default_tab", option, sizeof(option))) {
    const std::string tab(option);
    panel.tab = tab == "emoji" ? 1 : tab == "kaomoji" ? 2 : tab == "symbol" ? 3 : 0;
  }
  m_emoji.Configure(std::move(panel));
  cfg.mixed = flag("mixed_input/enabled", true);
  cfg.mixed_min = number("mixed_input/english_min_keys", 3, 2, 12);
  cfg.mixed_max = number("mixed_input/max_keys", 64, cfg.mixed_min, 64);
  cfg.mixed_limit = number("mixed_input/max_candidates", 5, 1, 5);
  cfg.mixed_delay = number("mixed_input/debounce_ms", 35, 0, 500);
  cfg.protect_english = flag("mixed_input/protect_english", true);
  cfg.mixed_context = flag("mixed_input/context_enabled", true);
  m_mixed_identifiers = cfg.mixed && flag("mixed_input/protect_identifiers", true);
  m_mixed_completion = flag("mixed_input/english_completion", true);
  cfg.mixed_flags = (flag("mixed_input/sentence", true) ? 1 : 0) |
                    (m_mixed_completion ? 2 : 0) |
                    (flag("mixed_input/restore_case", true) ? 4 : 0) |
                    (flag("mixed_input/technical_terms", true) ? 8 : 0) |
                    (flag("mixed_input/auto_space", true) ? 16 : 0) |
                    (m_mixed_identifiers ? 32 : 0);
  m_mixed_learn = cfg.mixed && flag("mixed_input/learn_choices", true);
  if (m_mixed_learn) {
    m_mixed_memory.set_max_entries(number("mixed_input/max_entries", 20000, 1, 100000));
    m_mixed_memory.Load((WeaselUserDataPath() / L"mixed_choices.tsv").wstring());
  }
  {
    std::lock_guard<std::mutex> lock(m_mode_mutex);
    int deployed = config && rime_api->config_get_string(
        config, "mixed_input/mode", option, sizeof(option)) ? mixed::Parse(option) : -1;
    m_deployed_mode = deployed < 0 ? mixed::Balanced : deployed;
    m_mode.store(m_deployed_mode);
  }
  MixedMode();
  cfg.correction = flag("correction/enabled", true);
  cfg.correction_min = number("correction/min_keys", 4, 4, 24);
  cfg.correction_max = number("correction/max_keys", 24, cfg.correction_min, 24);
  cfg.correction_delay = number("correction/debounce_ms", 60, 0, 500);
  m_correct_position = number("correction/position", 2, 1, 9);
  m_correct_promote = flag("correction/promote_when_broken", false);
  m_correct_hint = flag("correction/show_corrected_pinyin", true);

  Bool prefer_generated = False;
  if (config)
    rime_api->config_get_bool(config, "p2c/prefer_generated", &prefer_generated);
  m_p2c_prefer_generated = !!prefer_generated;
  m_p2c_position = 0;
  int position = 0;
  if (config && rime_api->config_get_int(config, "p2c/position", &position) &&
      position > 0) {
    m_p2c_position = position;
  }
  Bool show_source = False;
  if (config)
    rime_api->config_get_bool(config, "p2c/show_source", &show_source);
  m_p2c_show_source = !!show_source;
  Bool learn_choices = True;
  if (config)
    rime_api->config_get_bool(config, "p2c/learn_choices", &learn_choices);
  m_p2c_learn_choices = !!learn_choices;
  m_p2c_memory.Load((WeaselUserDataPath() / L"p2c_choices.tsv").wstring());
  m_p2c_marker = L"✦";
  m_p2c_marker_position = "prefix";
  if (config) {
    std::vector<char> value(4096, 0);
    if (rime_api->config_get_string(config, "p2c/marker", value.data(),
                                     static_cast<int>(value.size())))
      m_p2c_marker = u8tow(value.data());
    if (rime_api->config_get_string(config, "p2c/marker_position", value.data(),
                                     static_cast<int>(value.size()))) {
      std::string position(value.data());
      if (position == "prefix" || position == "comment" || position == "none")
        m_p2c_marker_position = position;
      else
        LOG(WARNING) << "p2c: invalid marker_position, using prefix";
    }
  }

  Bool p2c_enabled = True;
  if (config)
    rime_api->config_get_bool(config, "p2c/enabled", &p2c_enabled);

  Bool trigram_enabled = True;
  if (config)
    rime_api->config_get_bool(config, "trigram/enabled", &trigram_enabled);
  m_trigram_enabled = !!trigram_enabled;

  Bool zhiyi_enabled = True;
  if (config)
    rime_api->config_get_bool(config, "zhiyi/enabled", &zhiyi_enabled);
  m_zhiyi_enabled = !!zhiyi_enabled;

  if (config && RIME_API_AVAILABLE(rime_api, config_get_double)) {
    double weight = 0.0;
    if (rime_api->config_get_double(config, "trigram/weight", &weight) &&
        weight >= 0.0)
      m_trigram_weight = weight;
    if (rime_api->config_get_double(config, "zhiyi/weight", &weight) &&
        weight >= 0.0)
      m_zhiyi_weight = weight;
  }

  if (!cfg.mixed && !p2c_enabled && !m_trigram_enabled && !m_zhiyi_enabled) {
    LOG(INFO) << "p2c/trigram/zhiyi: disabled by config";
    m_rerank_enabled.store(false);
    m_p2c.Stop();
    return;
  }

  wchar_t exe_path[MAX_PATH] = {0};
  if (!::GetModuleFileNameW(NULL, exe_path, MAX_PATH)) {
    LOG(WARNING) << "p2c: cannot locate server executable";
    return;
  }
  std::wstring dir(exe_path);
  size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos)
    dir.resize(slash);

  cfg.dll_path = dir + L"\\weasel_p2c.dll";

  auto is_file = [](const std::wstring& path) {
    DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES &&
           !(attr & FILE_ATTRIBUTE_DIRECTORY);
  };
  auto is_dir = [](const std::wstring& path) {
    DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES &&
           (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
  };
  auto read_config_path = [&](const char* key) {
    std::wstring out;
    if (config) {
      std::vector<char> buf(4096, 0);
      if (rime_api->config_get_string(config, key, buf.data(),
                                      static_cast<int>(buf.size()) - 1))
        out = u8tow(buf.data());
    }
    return out;
  };

  if (p2c_enabled) {
    std::wstring model = read_config_path("p2c/model");
    if (model.empty()) {
      // 安装目录和用户数据目录都认，先到先得
      std::wstring beside_exe = dir + L"\\hanzhang-tongbian-small.qjm";
      std::wstring in_user_data =
          (WeaselUserDataPath() / L"hanzhang-tongbian-small.qjm").wstring();
      for (const auto& candidate : {beside_exe, in_user_data}) {
        if (is_file(candidate)) {
          model = candidate;
          break;
        }
      }
    }
    cfg.model_path = model;
  }

  if (m_trigram_enabled) {
    std::wstring tri_model = read_config_path("trigram/model");
    if (tri_model.empty()) {
      const std::wstring user_full =
          (WeaselUserDataPath() / L"zhangju-full.qjm").wstring();
      const std::wstring user_lite =
          (WeaselUserDataPath() / L"zhangju-lite.qjm").wstring();
      for (const auto& candidate :
           {dir + L"\\zhangju-full.qjm", user_full,
            dir + L"\\zhangju-lite.qjm", user_lite}) {
        if (is_file(candidate)) {
          tri_model = candidate;
          break;
        }
      }
    }
    cfg.trigram_model_path = tri_model;
  }

  if (m_zhiyi_enabled) {
    std::wstring zhiyi_dir = read_config_path("zhiyi/model");
    if (zhiyi_dir.empty()) {
      const std::wstring beside_exe = dir + L"\\zhiyi";
      const std::wstring in_user_data =
          (WeaselUserDataPath() / L"zhiyi").wstring();
      for (const auto& candidate : {beside_exe, in_user_data}) {
        if (is_dir(candidate)) {
          zhiyi_dir = candidate;
          break;
        }
      }
    }
    cfg.zhiyi_model_dir = zhiyi_dir;
  }

  if (cfg.model_path.empty() && cfg.trigram_model_path.empty() &&
      cfg.zhiyi_model_dir.empty() && !cfg.mixed) {
    LOG(INFO) << "p2c: no neural model files found, running without them";
    m_rerank_enabled.store(false);
    m_p2c.Stop();
    return;
  }

  if (config) {
    int value = 0;
    Bool diagnostics = False;
    rime_api->config_get_bool(config, "zhiyi/diagnostics", &diagnostics);
    m_zhiyi_diagnostics = !!diagnostics;
    if (rime_api->config_get_int(config, "zhiyi/candidate_limit", &value))
      m_zhiyi_limit = std::clamp(value, 2, 32);
    if (rime_api->config_get_int(config, "zhiyi/debounce_ms", &value))
      cfg.zhiyi_debounce_ms = std::clamp(value, 0, 200);
    if (rime_api->config_get_int(config, "p2c/debounce_ms", &value) && value > 0)
      cfg.debounce_ms = value;
    if (rime_api->config_get_int(config, "p2c/beam", &value) && value > 0)
      cfg.beam = value;
    if (rime_api->config_get_int(config, "p2c/min_keys", &value) && value > 0)
      cfg.min_keys = value;
  }

  m_p2c.SetReadyCallback(&RimeWithWeaselHandler::OnP2cReady, this);
  if (m_p2c.Start(cfg)) {
    if (!m_p2c.error().empty())
      LOG(WARNING) << "partial model load: " << wtou8(m_p2c.error());
    if (m_zhiyi_enabled && !m_p2c.zhiyi_available())
      LOG(WARNING) << "zhiyi: model directory or compatible DLL unavailable";
    m_p2c_enabled = m_p2c.available() || m_p2c.mixed_available();
    if (m_p2c.available())
      LOG(INFO) << "p2c: model loaded from " << wtou8(cfg.model_path);
    if (m_p2c.trigram_available())
      LOG(INFO) << "trigram: model loaded from "
                << wtou8(cfg.trigram_model_path);
    if (m_p2c.zhiyi_available())
      LOG(INFO) << "zhiyi: model loaded from " << wtou8(cfg.zhiyi_model_dir);
    m_rerank_enabled.store((m_trigram_enabled && m_p2c.trigram_available()) ||
                           (m_zhiyi_enabled && m_p2c.zhiyi_available()));
  } else {
    m_rerank_enabled.store(false);
    LOG(WARNING) << "p2c: unavailable, " << wtou8(m_p2c.error());
  }
}

int RimeWithWeaselHandler::MixedMode() {
  std::lock_guard<std::mutex> lock(m_mode_mutex);
  int mode = m_deployed_mode;
  if (weasel::mixed::FileMode(WeaselUserDataPath() / L"weasel.custom.yaml", mode))
    m_mode.store(mode);
  return m_mode.load();
}

bool RimeWithWeaselHandler::SetMixedMode(int mode) {
  if (mode < 0 || mode > 2)
    return false;
  std::lock_guard<std::mutex> lock(m_mode_mutex);
  int value = m_mode.load();
  if (!weasel::mixed::FileMode(WeaselUserDataPath() / L"weasel.custom.yaml",
                               value, mode))
    return false;
  m_mode.store(value);
  return true;
}

bool RimeWithWeaselHandler::_HasAnyNeuralModel() const {
  return m_p2c_enabled ||
         (m_rerank_enabled.load() &&
          ((m_trigram_enabled && m_p2c.trigram_available()) ||
           (m_zhiyi_enabled && m_p2c.zhiyi_available())));
}

std::string RimeWithWeaselHandler::_EffectiveContext(
    WeaselSessionId ipc_id,
    const std::string& in_comp_prefix) {
  std::string base;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end()) {
      base = it->second.has_surrounding
                 ? it->second.surrounding_before
                 : it->second.last_committed;
    }
  }
  if (base.empty())
    return TailUtf8Codepoints(in_comp_prefix, 64);
  if (in_comp_prefix.empty())
    return base;
  return TailUtf8Codepoints(base + in_comp_prefix, 64);
}

void RimeWithWeaselHandler::SetUIRefreshCallback(
    std::function<void()> callback) {
  m_ui_refresh = std::move(callback);
}

void RimeWithWeaselHandler::OnP2cReady(uintptr_t session_key, void* context) {
  // 工作线程 → 服务端消息线程。这里只发个信号，真正取数据在主线程做。
  auto* self = static_cast<RimeWithWeaselHandler*>(context);
  if (self && self->m_ui_refresh)
    self->m_ui_refresh();
}

void RimeWithWeaselHandler::RefreshUI() {
  // 已经在主线程了。候选窗口在 TSF 那边，这里只负责把 server 侧的 UI
  // 和"来过一次"的记录更新掉，真正的重画由 TSF 的定时器拉走。
  if (m_disabled || !m_active_session)
    return;
  _UpdateUI(m_active_session);
}

void RimeWithWeaselHandler::FetchContext(WeaselSessionId ipc_id, EatLine eat) {
  if (m_disabled || ipc_id == 0)
    return;
  _Respond(ipc_id, eat, /*include_commit=*/false);
}

void RimeWithWeaselHandler::UpdateSurroundingText(LPWSTR buffer,
                                                  WeaselSessionId ipc_id) {
  if (m_disabled || !buffer || ipc_id == 0)
    return;
  wbufferstream bs(buffer, WEASEL_IPC_BUFFER_LENGTH);
  std::wstring line;
  bool private_input = false;
  const std::wstring kKey = L"surrounding=";
  while (std::getline(bs, line)) {
    if (!line.empty() && line.back() == L'\r')
      line.pop_back();
    if (line == L".")
      break;
    if (line == L"private=1") {
      private_input = true;
      m_emoji.Close(ipc_id);
      continue;
    }
    if (starts_with(line, kKey)) {
      std::string utf8 = wtou8(line.substr(kKey.length()));
      std::string trimmed = TailUtf8Codepoints(utf8, 64);
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      auto& session = m_p2c_sessions[ipc_id];
      // An explicit empty TSF snapshot also clears history (private fields,
      // caret at start, unreadable documents). First-key polls use this value.
      if (session.private_input && !private_input)
        session.suppressed = false;
      session.private_input = private_input;
      if (private_input) {
        session.literal = {};
        trimmed.clear();
        session.zhiyi_pending = false;
        session.zhiyi_identity.clear();
        session.suppressed = true;
        session.active = false;
        session.frozen = false;
        session.displayed.clear();
        session.visual_to_librime.clear();
        m_p2c.Clear(ipc_id);
      }
      session.has_surrounding = true;
      session.last_committed.clear();
      session.surrounding_before = std::move(trimmed);
    }
  }
}

bool RimeWithWeaselHandler::_P2cCurrentKeys(WeaselSessionId ipc_id,
                                            std::string* keys,
                                            std::wstring* prefix,
                                            std::string* identity) {
  if (!m_p2c_enabled)
    return false;
  RimeSessionId session_id = to_session_id(ipc_id);
  if (!session_id)
    return false;
  const char* input = rime_api->get_input(session_id);
  if (!input)
    return false;
  const std::string raw(input);
  RIME_STRUCT(RimeContext, ctx);
  if (!rime_api->get_context(session_id, &ctx))
    return false;
  weasel::P2cComposition snapshot;
  bool valid = ctx.composition.preedit && ctx.composition.sel_start >= 0 &&
      weasel::P2cReadComposition(raw, ctx.composition.preedit,
          static_cast<size_t>(ctx.composition.sel_start),
          rime_api->get_caret_pos(session_id), &snapshot);
  const bool mix = ctx.composition.sel_start == 0 &&
      rime_api->get_caret_pos(session_id) == raw.size() && m_p2c.CanMix(raw);
  if (mix) {
    // Use original case even when Rime formats a syllable differently.
    snapshot.keys = raw;
    snapshot.prefix.clear();
    snapshot.identity = raw + "\n\n" + raw;
  }
  rime_api->free_context(&ctx);
  if (!mix && (!valid || !m_p2c.WorthAsking(snapshot.keys, raw == snapshot.keys)))
    return false;
  if (keys)
    *keys = snapshot.keys;
  if (prefix)
    *prefix = u8tow(snapshot.prefix.c_str());
  if (identity)
    *identity = snapshot.identity;
  return true;
}

void RimeWithWeaselHandler::_P2cSchedule(WeaselSessionId ipc_id) {
  if (!_HasAnyNeuralModel())
    return;

  RimeSessionId session_id = to_session_id(ipc_id);
  RIME_STRUCT(RimeStatus, status);
  bool composing = false;
  bool ascii_mode = false;
  if (session_id && rime_api->get_status(session_id, &status)) {
    composing = !!status.is_composing;
    ascii_mode = !!status.is_ascii_mode;
    rime_api->free_status(&status);
  }

  if (!composing || ascii_mode) {
    _P2cClear(ipc_id);
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end())
      it->second.surrounding_before.clear();
    return;
  }

  std::string comp_key;
  const char* input = rime_api->get_input(session_id);
  if (input)
    comp_key.assign(input);
  comp_key.push_back('\n');
  RIME_STRUCT(RimeContext, ctx);
  if (rime_api->get_context(session_id, &ctx)) {
    if (ctx.composition.preedit)
      comp_key.append(ctx.composition.preedit);
    comp_key.push_back('\n');
    comp_key.append(std::to_string(ctx.composition.sel_start));
    comp_key.push_back('\n');
    comp_key.append(std::to_string(rime_api->get_caret_pos(session_id)));
    rime_api->free_context(&ctx);
  }

  bool comp_changed = false;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto& session = m_p2c_sessions[ipc_id];
    if (session.private_input)
      return;
    if (session.last_comp_key != comp_key) {
      session.last_comp_key = std::move(comp_key);
      session.frozen = false;
      session.displayed.clear();
      session.suppressed = false;
      session.active = false;
      session.highlight = 0;
      session.visual_to_librime.clear();
      session.zhiyi_pending = false;
      comp_changed = true;
    }
  }

  std::string keys, identity;
  std::wstring prefix;
  if (!m_p2c_enabled || !_P2cCurrentKeys(ipc_id, &keys, &prefix, &identity)) {
    bool had_p2c = false;
    {
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      auto& session = m_p2c_sessions[ipc_id];
      had_p2c = !session.keys.empty() || !session.identity.empty();
      session.keys.clear();
      session.identity.clear();
      session.prefix.clear();
      session.top_text.clear();
    }
    if (had_p2c || comp_changed)
      m_p2c.Clear(ipc_id);
    return;
  }

  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto& session = m_p2c_sessions[ipc_id];
    if (session.identity == identity)
      return;  // 输入没变，之前那次已经算过（或者正在算）
    session.keys = keys;
    session.generation_consumed = false;
    session.identity = identity;
    session.prefix = prefix;
    session.active = false;
    session.suppressed = false;
    session.top_text.clear();
    session.mixed_texts.clear();
    session.visual_to_librime.clear();
  }
  m_p2c.Clear(ipc_id);
  const bool whole = identity == keys + "\n\n" + keys;
  const bool mix = whole && m_p2c.CanMix(keys);
  bool correct = whole && m_p2c.NeedsCorrection(keys);
  if (correct && m_p2c_learn_choices) {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    if (m_raw_exceptions.count(keys)) {
      correct = false;
      if (!mix) {
        m_p2c_sessions[ipc_id].generation_consumed = true;
        return;
      }
    }
  }
  std::string preference;
  bool prefix_match = false;
  if (mix && m_mixed_learn) {
    auto key = MixedKey(keys);
    if (!m_mixed_memory.Best(key, &preference) && m_mixed_completion)
      prefix_match = m_mixed_memory.Completion(key, &preference);
  }
  m_p2c.Request(ipc_id, keys, correct,
                mix || (correct && m_rerank_enabled.load()) ? _EffectiveContext(ipc_id, "") : "",
                mix ? m_mode.load() : -1, preference, prefix_match);
}

void RimeWithWeaselHandler::_P2cClear(WeaselSessionId ipc_id) {
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end()) {
      it->second.active = false;
      it->second.suppressed = false;
      it->second.keys.clear();
      it->second.identity.clear();
      it->second.prefix.clear();
      it->second.top_text.clear();
      it->second.mixed_texts.clear();
      it->second.frozen = false;
      it->second.displayed.clear();
      it->second.last_comp_key.clear();
      it->second.visual_to_librime.clear();
      it->second.zhiyi_identity.clear();
      it->second.zhiyi_pending = false;
      it->second.highlight = 0;
    }
  }
  m_p2c.Clear(ipc_id);
}

void RimeWithWeaselHandler::_P2cInvalidate(WeaselSessionId ipc_id) {
  // 只把"正在注入/重排"这个状态撤掉，keys 留着：输入没变时不必重算。
  std::lock_guard<std::mutex> lock(m_p2c_mutex);
  auto it = m_p2c_sessions.find(ipc_id);
  if (it != m_p2c_sessions.end()) {
    it->second.active = false;
    it->second.frozen = false;
    it->second.suppressed = true;
    it->second.highlight = 0;
    it->second.visual_to_librime.clear();
    it->second.zhiyi_pending = false;
  }
}

bool RimeWithWeaselHandler::_P2cWaiting(WeaselSessionId ipc_id) {
  if (!_HasAnyNeuralModel())
    return false;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end() && (it->second.frozen || it->second.private_input))
      return false;
    if (it != m_p2c_sessions.end() && it->second.zhiyi_pending &&
        !it->second.suppressed) {
      // A result arriving after _P2cInject has not been displayed yet.
      // Only the consumer clears pending, otherwise a fast worker can lose
      // its last refresh.
      return m_rerank_enabled.load();
    }
  }
  if (!m_p2c_enabled)
    return false;
  std::string keys;
  if (!_P2cCurrentKeys(ipc_id, &keys))
    return false;
  std::lock_guard<std::mutex> lock(m_p2c_mutex);
  auto it = m_p2c_sessions.find(ipc_id);
  if (it == m_p2c_sessions.end() || it->second.keys != keys ||
      it->second.suppressed)
    return false;
  // 空结果、错误和去重也属于完成，不能继续轮询。
  return !it->second.generation_consumed;
}

std::wstring RimeWithWeaselHandler::_P2cTakeCommit(WeaselSessionId ipc_id) {
  std::lock_guard<std::mutex> lock(m_p2c_mutex);
  auto it = m_p2c_sessions.find(ipc_id);
  if (it == m_p2c_sessions.end())
    return std::wstring();
  std::wstring text;
  text.swap(it->second.commit_text);
  return text;
}

void RimeWithWeaselHandler::_P2cInject(WeaselSessionId ipc_id,
                                       CandidateInfo& cinfo) {
  if (!_HasAnyNeuralModel() || ipc_id == 0)
    return;
  RimeSessionId session_id = to_session_id(ipc_id);
  if (!session_id || rime_api->get_option(session_id, "ascii_mode"))
    return;
  if (m_p2c_show_source) {
    for (auto& comment : cinfo.comments)
      comment.str.append(L"〔Rime〕");
  }
  char preferred[1024] = {};
  if (cinfo.candies.empty())
    cinfo.highlighted = 0;
  const bool learned = !cinfo.candies.empty() && rime_api->get_property(session_id, "contextual_pair_preferred",
                             preferred, sizeof(preferred)) &&
      cinfo.candies.front().str == u8tow(preferred);
  // 只在第一页、且用户还没动过高亮时重排/插项：动过了就别打扰
  if (cinfo.currentPage != 0) {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end())
      it->second.visual_to_librime.clear();
    return;
  }

  std::string keys, identity;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end()) {
      if (it->second.private_input)
        return;
      if (it->second.frozen && !it->second.displayed.empty()) {
        cinfo = it->second.displayed;
        cinfo.highlighted = it->second.highlight;
        return;
      }
      if (it->second.suppressed || (!it->second.active && cinfo.highlighted != 0))
        return;
      // The next response owns a fresh mapping, including when the new
      // context produces no changes or is still awaiting scores.
      it->second.active = false;
      it->second.visual_to_librime.clear();
      keys = it->second.keys;
      identity = it->second.identity;
    } else if (cinfo.highlighted != 0) {
      return;
    }
  }

  const size_t n_cands = cinfo.candies.size();
  std::vector<int> visual_to_librime;

  const bool rerank_on = m_rerank_enabled.load();
  const bool want_trigram = rerank_on && m_trigram_enabled && m_p2c.trigram_available();
  const bool want_zhiyi = rerank_on && m_zhiyi_enabled && m_p2c.zhiyi_available();
  if ((want_trigram || want_zhiyi) && n_cands >= 2) {
    std::string in_comp_prefix;
    weasel::RerankPreedit parsed;
    bool parsed_ok = false;
    bool partial_takeover = false;
    {
      RIME_STRUCT(RimeContext, ctx);
      if (rime_api->get_context(session_id, &ctx)) {
        if (ctx.composition.preedit) {
          std::string preedit(ctx.composition.preedit);
          size_t sel_start =
              ctx.composition.sel_start >= 0
                  ? static_cast<size_t>(ctx.composition.sel_start)
                  : 0;
          if (sel_start > preedit.size())
            sel_start = preedit.size();
          in_comp_prefix = preedit.substr(0, sel_start);
          partial_takeover = (sel_start > 0);
          parsed_ok =
              weasel::ParseRerankPreedit(preedit.substr(sel_start), &parsed);
        }
        rime_api->free_context(&ctx);
      }
    }

    const std::string effective_context =
        _EffectiveContext(ipc_id, in_comp_prefix);
    const bool single = !partial_takeover && parsed.syllables.size() == 1;
    if (single && effective_context.empty() && keys.empty()) {
      if (m_zhiyi_diagnostics)
        LOG(INFO) << "zhiyi: single syllable awaiting context";
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      auto& session = m_p2c_sessions[ipc_id];
      session.zhiyi_pending = false;
      session.active = false;
      session.visual_to_librime.clear();
      return;
    }
    const size_t top_k = n_cands < 9 ? n_cands : 9;
    std::vector<Text> extra_comments;
    std::vector<std::string> cand_utf8;
    std::vector<size_t> eligible;
    // Rime already ranks standalone words by dictionary and user frequency.
    // Preserve an explicit contextual-pair preference for complete words.
    if (parsed_ok && !effective_context.empty() &&
        (partial_takeover || single || !learned)) {
      cand_utf8.reserve(top_k);
      for (size_t i = 0; i < top_k; ++i)
        cand_utf8.push_back(wtou8(unescape_string(cinfo.candies[i].str)));
      // Score additional homophones without changing Rime's page size.
      const size_t limit = single ? m_zhiyi_limit : m_multi_limit;
      if (!partial_takeover && parsed.syllables.size() <= 4 &&
          !effective_context.empty() && !cinfo.is_last_page &&
          n_cands == top_k && n_cands < limit &&
          RIME_API_AVAILABLE(rime_api, candidate_list_from_index) &&
          RIME_API_AVAILABLE(rime_api, select_candidate)) {
        RimeCandidateListIterator iter{};
        if (rime_api->candidate_list_from_index(session_id, &iter,
                                                static_cast<int>(n_cands))) {
          while (cand_utf8.size() < limit &&
                 rime_api->candidate_list_next(&iter)) {
            if (!iter.candidate.text || iter.index != static_cast<int>(cand_utf8.size()))
              break;
            cand_utf8.emplace_back(iter.candidate.text);
            Text comment;
            if (iter.candidate.comment)
              comment.str = escape_string(u8tow(iter.candidate.comment));
            extra_comments.push_back(std::move(comment));
          }
          rime_api->candidate_list_end(&iter);
        }
      }
      eligible = partial_takeover
                     ? weasel::SelectRerankCandidatesAnyLength(cand_utf8)
                     : weasel::SelectRerankCandidates(cand_utf8,
                                                      parsed.syllables.size());
    }

    if (m_zhiyi_diagnostics)
      LOG(INFO) << "rerank: context_chars=" << weasel::CountUtf8Codepoints(effective_context)
                << " syllables=" << parsed.syllables.size()
                << " eligible=" << eligible.size();
    if (eligible.size() < 2) {
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      m_p2c_sessions[ipc_id].zhiyi_pending = false;
    } else {
      auto prior = [&](size_t rank, bool neural) {
        return weasel::RankPrior(rank, parsed.syllables.size(),
                                 !effective_context.empty(), learned, neural);
      };
      std::vector<std::string> eligible_cands;
      eligible_cands.reserve(eligible.size());
      for (size_t idx : eligible)
        eligible_cands.push_back(cand_utf8[idx]);

      std::vector<double> combined(eligible.size(), 0.0);
      bool have_scores = false;

      auto score_tri_term = [&](size_t k, const std::vector<double>& tri_scores,
                                bool has_tri) -> double {
        if (!has_tri)
          return 0.0;
        if (!partial_takeover)
          return m_trigram_weight * tri_scores[k];
        const size_t cp = weasel::CountUtf8Codepoints(eligible_cands[k]);
        const double normalized =
            cp > 0 ? (tri_scores[k] / static_cast<double>(cp)) * 2.0
                   : tri_scores[k];
        return m_trigram_weight * normalized;
      };

      if (want_zhiyi) {
        const bool calibrate = !partial_takeover && parsed.syllables.size() == 2;
        std::string zhiyi_id = (calibrate ? "word\n" : "raw\n") +
                               effective_context + "\n" + parsed.keys;
        for (const auto& syllable : parsed.syllables)
          zhiyi_id.append("'").append(syllable);
        for (const auto& c : eligible_cands) {
          zhiyi_id.push_back('\t');
          zhiyi_id.append(c);
        }

        // Once a user has had time to read a single-character list,
        // do not promote a late result under the selection key.
        if (single) {
          std::lock_guard<std::mutex> lock(m_p2c_mutex);
          auto& session = m_p2c_sessions[ipc_id];
          if (session.zhiyi_pending && session.zhiyi_identity == zhiyi_id &&
              std::chrono::steady_clock::now() - session.zhiyi_started >
                  std::chrono::milliseconds(250)) {
            session.zhiyi_pending = false;
            session.suppressed = true;
            if (m_zhiyi_diagnostics)
              LOG(INFO) << "zhiyi: expired single syllable";
            return;
          }
        }
        std::vector<double> zhiyi_scores;
        if (m_p2c.ZhiyiResult(ipc_id, zhiyi_id, &zhiyi_scores)) {
          {
            std::lock_guard<std::mutex> lock(m_p2c_mutex);
            m_p2c_sessions[ipc_id].zhiyi_pending = false;
          }
          const bool has_zhiyi = zhiyi_scores.size() == eligible_cands.size();
          std::vector<double> tri_scores;
          const bool has_tri =
              want_trigram && !effective_context.empty() &&
              m_p2c.ScoreTrigram(effective_context, eligible_cands, &tri_scores) &&
              tri_scores.size() == eligible_cands.size();
          if (m_zhiyi_diagnostics)
            LOG(INFO) << "zhiyi: scores=" << zhiyi_scores.size() << " trigram=" << has_tri;
          if (has_zhiyi) {
            if (partial_takeover) {
              for (size_t k = 0; k < eligible.size(); ++k) {
                combined[k] = m_zhiyi_weight * zhiyi_scores[k] +
                              score_tri_term(k, tri_scores, has_tri);
              }
            } else {
              for (size_t k = 0; k < eligible.size(); ++k) {
                combined[k] = weasel::ContextScore(
                    m_zhiyi_weight * zhiyi_scores[k], score_tri_term(k, tri_scores, has_tri),
                    eligible[k], parsed.syllables.size(), !effective_context.empty(), learned);
              }
            }
            have_scores = true;
          } else if (has_tri) {
            for (size_t k = 0; k < eligible.size(); ++k) {
              const size_t orig_rank = eligible[k];
              combined[k] = score_tri_term(k, tri_scores, true) +
                            (partial_takeover ? 0.0
                                              : prior(orig_rank, false));
            }
            have_scores = true;
          }
        } else {
          std::string joined_syls;
          for (size_t j = 0; j < parsed.syllables.size(); ++j) {
            if (j > 0)
              joined_syls.push_back(',');
            joined_syls.append(parsed.syllables[j]);
          }
          std::vector<std::string> syllables_utf8(eligible_cands.size(),
                                                  joined_syls);

          bool should_request = false;
          {
            std::lock_guard<std::mutex> lock(m_p2c_mutex);
            auto& session = m_p2c_sessions[ipc_id];
            if (session.zhiyi_identity != zhiyi_id || !session.zhiyi_pending) {
              session.zhiyi_identity = zhiyi_id;
              session.zhiyi_pending = true;
              session.zhiyi_started = std::chrono::steady_clock::now();
              should_request = true;
            }
          }
          if (should_request) {
            m_p2c.RequestZhiyi(ipc_id, zhiyi_id, effective_context, parsed.keys,
                               eligible_cands, syllables_utf8, calibrate);
          }
        }
      } else if (want_trigram && !effective_context.empty()) {
        std::vector<double> tri_scores;
        if (m_p2c.ScoreTrigram(effective_context, eligible_cands, &tri_scores) &&
            tri_scores.size() == eligible_cands.size()) {
          for (size_t k = 0; k < eligible.size(); ++k) {
            const size_t orig_rank = eligible[k];
            combined[k] = score_tri_term(k, tri_scores, true) +
                          (partial_takeover ? 0.0
                                            : prior(orig_rank, false));
          }
          have_scores = true;
        }
      }

      if (have_scores) {
        std::vector<size_t> eligible_order(eligible.size());
        for (size_t k = 0; k < eligible.size(); ++k)
          eligible_order[k] = k;
        std::stable_sort(eligible_order.begin(), eligible_order.end(),
                         [&](size_t a, size_t b) {
                           return combined[a] > combined[b];
                         });
        const auto order = weasel::VisibleOrder(n_cands, eligible, eligible_order);
        const size_t winner = eligible[eligible_order.front()];
        if (m_zhiyi_diagnostics)
          LOG(INFO) << "rerank: winner_index=" << winner;

        bool changed = false;
        for (size_t i = 0; i < top_k; ++i) {
          if (order[i] != i) {
            changed = true;
            break;
          }
        }
        if (changed) {
          std::vector<Text> new_candies(order.size());
          std::vector<Text> new_comments(order.size());
          auto new_labels = cinfo.labels;
          if (order.size() > n_cands) {
            Text label;
            label.str = std::to_wstring(order.size() % 10);
            new_labels.push_back(label);
          }
          visual_to_librime.resize(order.size());
          for (size_t i = 0; i < order.size(); ++i) {
            size_t src = order[i];
            if (src < n_cands) {
              new_candies[i] = std::move(cinfo.candies[src]);
              new_comments[i] = std::move(cinfo.comments[src]);
            } else {
              new_candies[i].str = escape_string(u8tow(cand_utf8[src].c_str()));
              new_comments[i] = extra_comments[src - n_cands];
            }
            visual_to_librime[i] = static_cast<int>(src);
          }
          cinfo.candies = std::move(new_candies);
          cinfo.comments = std::move(new_comments);
          cinfo.labels = std::move(new_labels);
          RenumberNumericLabels(cinfo.labels);

          std::lock_guard<std::mutex> lock(m_p2c_mutex);
          auto& session = m_p2c_sessions[ipc_id];
          if (!session.active)
            session.highlight = 0;
          session.active = true;
          session.visible_count = static_cast<int>(cinfo.candies.size());
          session.page_size = static_cast<int>(n_cands);
          session.displayed = cinfo;
          session.visual_to_librime = visual_to_librime;
          if (session.highlight >= session.visible_count)
            session.highlight = 0;
          cinfo.highlighted = session.highlight;
        }
      }
    }
  }

  if (!m_p2c_enabled || keys.empty())
    return;

  std::string current_keys, current_identity;
  if (!_P2cCurrentKeys(ipc_id, &current_keys, nullptr, &current_identity) ||
      current_keys != keys || current_identity != identity)
    return;
  std::vector<std::wstring> texts;
  std::wstring spelling;
  int mixed_position = 0;
  if (!m_p2c.Result(ipc_id, keys, &texts, &spelling, &mixed_position))
    return;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    m_p2c_sessions[ipc_id].generation_consumed = true;
  }
  if (texts.empty())
    return;

  if (mixed_position) {
    if (learned && m_mode.load() != mixed::English)
      mixed_position = (std::max)(2, mixed_position);
    if (!InsertMixed(cinfo, visual_to_librime, texts, mixed_position))
      return;
    RenumberNumericLabels(cinfo.labels);
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto& session = m_p2c_sessions[ipc_id];
    session.active = true;
    session.highlight = cinfo.highlighted = 0;
    session.page_size = static_cast<int>(n_cands);
    session.visible_count = static_cast<int>(cinfo.candies.size());
    session.displayed = cinfo;
    session.visual_to_librime = std::move(visual_to_librime);
    session.mixed_texts = std::move(texts);
    return;
  }
  if (learned)
    return;
  std::wstring top = texts.front();
  int learned_count = 0;
  if (m_p2c_learn_choices) {
    std::string learned_text;
    int count = 0;
    if (m_p2c_memory.Best(keys, &learned_text, &count) &&
        !learned_text.empty()) {
      if (top != u8tow(learned_text))
        spelling.clear();
      top = u8tow(learned_text);
      learned_count = count;
    }
  }
  if (top.empty())
    return;
  // 词库已经给出这句了，位置照旧，不需要额外那条
  for (size_t i = 0; i < cinfo.candies.size(); ++i) {
    if (cinfo.candies[i].str == top) {
      if (m_p2c_show_source && i < cinfo.comments.size())
        cinfo.comments[i].str.append(L"〔通变同文〕");
      return;
    }
  }

  Text candidate;
  candidate.str = top;
  Text comment;
  // 标记只进入显示文本，session.top_text 始终保存原始生成内容。
  if (!m_p2c_marker.empty()) {
    if (m_p2c_marker_position == "prefix")
      candidate.str = m_p2c_marker + L" " + top;
    else if (m_p2c_marker_position == "comment")
      comment.str = m_p2c_marker;
  }
  if (!spelling.empty() && m_correct_hint)
    comment.str.append(L"〔").append(spelling).append(L"〕");
  if (m_p2c_show_source)
    comment.str.append(spelling.empty() ? L"〔通变生成〕" : L"〔纠错〕");
  Text label;
  label.str = L"1";

  // 默认保留已显示的词库首选，模型只补充第二项；配置了 p2c/position 时按其 1-based 位次。
  int position = m_p2c_position;
  if (!spelling.empty()) {
    position = m_correct_position;
    const auto first = cinfo.candies.empty() ? std::string() : wtou8(cinfo.candies.front().str);
    if (m_correct_promote && weasel::IsPureChineseUtf8(first) &&
        weasel::CountUtf8Codepoints(first) == 1 && top.size() > 1)
      position = 1;
  }
  const int generated_index = weasel::P2cGeneratedIndex(
      position, m_p2c_prefer_generated, learned_count,
      static_cast<int>(cinfo.candies.size()));
  cinfo.candies.insert(cinfo.candies.begin() + generated_index, candidate);
  cinfo.comments.insert(cinfo.comments.begin() + generated_index, comment);
  cinfo.labels.insert(cinfo.labels.begin() + generated_index, label);
  // 插入后重排编号，免得出现两个“1”；自定义的选字键（不是纯数字）不动
  RenumberNumericLabels(cinfo.labels);
  // 显示与选择使用同一视觉索引。
  if (visual_to_librime.empty()) {
    visual_to_librime.resize(n_cands);
    for (size_t i = 0; i < n_cands; ++i)
      visual_to_librime[i] = static_cast<int>(i);
  }
  visual_to_librime.insert(visual_to_librime.begin() + generated_index, -1);

  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto& session = m_p2c_sessions[ipc_id];
    if (!session.active)
      session.highlight = 0;
    session.active = true;
    session.page_size = static_cast<int>(n_cands);
    session.displayed = cinfo;
    session.generated_index = generated_index;
    session.visible_count = static_cast<int>(cinfo.candies.size());
    session.visual_to_librime = std::move(visual_to_librime);
    if (session.highlight >= session.visible_count)
      session.highlight = 0;
    cinfo.highlighted = session.highlight;
    session.mixed_texts.clear();
    session.top_text = top;
  }
  DLOG(INFO) << "p2c: inserted generated candidate";
}

// -1 delegates to librime, 0 lets the application type a literal byte, 1
// commits the existing preedit plus its delimiter through the TSF edit session.
int RimeWithWeaselHandler::_MixedLiteral(const weasel::KeyEvent& event,
                                          WeaselSessionId ipc_id,
                                          EatLine eat) {
  if (event.mask & ibus::RELEASE_MASK)
    return -1;
  const auto id = to_session_id(ipc_id);
  const int key = event.keycode;
  if (key == ibus::Shift_L || key == ibus::Shift_R)
    return -1;
  const bool shortcut = event.mask & (ibus::CONTROL_MASK | ibus::ALT_MASK);
  // Avoid extra librime queries for ordinary letters and selection keys.
  if (key > 127 || std::string_view(":@_\\. +-").find(char(key)) == std::string_view::npos) {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it == m_p2c_sessions.end() || !it->second.literal.active) {
      if (it != m_p2c_sessions.end())
        it->second.literal.dash = false;
      return -1;
    }
  }
  std::string raw;
  if (const char* input = rime_api->get_input(id))
    raw = input;
  const bool allowed = !shortcut && !rime_api->get_option(id, "ascii_mode") &&
                       rime_api->get_caret_pos(id) == raw.size();
  mixed::Literal::Action action;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto& state = m_p2c_sessions[ipc_id];
    if (!allowed || state.private_input || state.frozen) {
      state.literal = {};
      return -1;
    }
    auto next = state.literal;
    action = next.Next(raw, key, m_mode.load() == mixed::English);
    if (action != mixed::Literal::Start)
      state.literal = next;
  }
  if (action == mixed::Literal::Normal)
    return -1;
  if (action == mixed::Literal::Pass) {
    _Respond(ipc_id, eat);
    return 0;
  }
  RIME_STRUCT(RimeContext, ctx);
  if (!rime_api->get_context(id, &ctx))
    return -1;
  bool whole = ctx.composition.sel_start == 0 && ctx.menu.page_no == 0 &&
               ctx.menu.highlighted_candidate_index <= 0;
  rime_api->free_context(&ctx);
  if (!whole)
    return -1;
  rime_api->clear_composition(id);
  _P2cClear(ipc_id);
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto& state = m_p2c_sessions[ipc_id];
    state.literal.active = true;
    state.commit_text = u8tow(raw) + static_cast<wchar_t>(key);
  }
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  return 1;
}

bool RimeWithWeaselHandler::_P2cSelectionKey(const weasel::KeyEvent& keyEvent,
                                             WeaselSessionId ipc_id) {
  if (!_HasAnyNeuralModel())
    return false;
  if (keyEvent.mask & ibus::Modifier::RELEASE_MASK)
    return false;
  if (keyEvent.mask & (ibus::Modifier::CONTROL_MASK | ibus::Modifier::ALT_MASK |
                       ibus::Modifier::SHIFT_MASK))
    return false;

  if (keyEvent.keycode == ibus::Keycode::Up ||
      keyEvent.keycode == ibus::Keycode::Down) {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it != m_p2c_sessions.end() && it->second.active) {
      int next = it->second.highlight +
          (keyEvent.keycode == ibus::Keycode::Up ? -1 : 1);
      if (next >= 0 && next < it->second.visible_count) {
        it->second.frozen = true;
        it->second.highlight = next;
        return true;
      }
    }
    return false;
  }

  // 这个键是不是"选第几个候选"？只看空格和数字键；
  // 回车（Return / KP_Enter）必须交给 rime 原生处理（例如英文 raw input 直接上屏）。
  int visual = -1;
  if (keyEvent.keycode == ibus::Keycode::space) {
    visual = -2;  // 用当前视觉高亮
  } else if (keyEvent.keycode == '0') {
    visual = 9;
  } else if (keyEvent.keycode >= '1' && keyEvent.keycode <= '9') {
    visual = keyEvent.keycode - '1';
  } else {
    return false;
  }

  if (visual == -2) {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it == m_p2c_sessions.end() || !it->second.active)
      return false;
    visual = it->second.highlight;
  }
  return visual >= 0 && _P2cSelectCandidate(static_cast<size_t>(visual), ipc_id);
}

bool RimeWithWeaselHandler::_P2cSelectCandidate(size_t visual,
                                               WeaselSessionId ipc_id) {
  if (!_HasAnyNeuralModel())
    return false;
  std::wstring top, prefix;
  std::string identity, keys;
  int librime_index = -1;
  bool mixed_choice = false;
  {
    std::lock_guard<std::mutex> lock(m_p2c_mutex);
    auto it = m_p2c_sessions.find(ipc_id);
    if (it == m_p2c_sessions.end() || !it->second.active ||
        visual >= static_cast<size_t>(it->second.visible_count))
      return false;
    top = it->second.top_text;
    prefix = it->second.prefix;
    identity = it->second.identity;
    keys = it->second.keys;
    if (!it->second.visual_to_librime.empty()) {
      if (visual >= it->second.visual_to_librime.size())
        return false;
      librime_index = it->second.visual_to_librime[visual];
      if (librime_index < 0 && !it->second.mixed_texts.empty()) {
        const size_t slot = static_cast<size_t>(-1 - librime_index);
        if (slot >= it->second.mixed_texts.size())
          return false;
        top = it->second.mixed_texts[slot];
        mixed_choice = true;
      }
    } else {
      librime_index = weasel::P2cLibrimeIndex(
          static_cast<int>(visual), it->second.generated_index);
    }
  }
  RimeSessionId session_id = to_session_id(ipc_id);
  if (!session_id)
    return false;

  if (librime_index < 0) {
    // 选模型那句：它可能不在 rime 的候选里，直接上屏并清掉组合
    std::string current_identity;
    if (top.empty() ||
        !_P2cCurrentKeys(ipc_id, nullptr, nullptr, &current_identity) ||
        current_identity != identity) {
      _P2cClear(ipc_id);
      return false;
    }
    const std::wstring full_commit = prefix + top;
    const std::string full_commit_u8 = wtou8(full_commit);
    {
      std::lock_guard<std::mutex> lock(m_p2c_mutex);
      auto& session = m_p2c_sessions[ipc_id];
      session.commit_text = full_commit;
      if (!session.has_surrounding)
        session.last_committed =
            TailUtf8Codepoints(session.last_committed + full_commit_u8, 64);
    }
    if (mixed_choice) {
      // Only learn explicitly chosen short dictionary words and mixed phrases.
      // Never learn raw Return, paths, addresses or long token-like strings.
      if (m_mixed_learn && keys.size() <= 24 &&
          keys.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") ==
              std::string::npos)
        m_mixed_memory.Record(MixedKey(keys), wtou8(top));
    } else if (m_p2c_learn_choices) {
      m_p2c_memory.Record(keys, wtou8(top));
    }
    rime_api->set_property(session_id, "p2c_last_commit",
                           full_commit_u8.c_str());
    rime_api->set_property(session_id, "p2c_last_commit_seq",
                           std::to_string(++m_p2c_commit_seq).c_str());
    rime_api->clear_composition(session_id);
    _P2cClear(ipc_id);
    DLOG(INFO) << "p2c: committed generated candidate";
    return true;
  }

  // Neural mappings only exist on page zero. Off-page winners need an
  // absolute index, never reinterpret their visible number on failure.
  if (RIME_API_AVAILABLE(rime_api, select_candidate))
    rime_api->select_candidate(session_id, static_cast<size_t>(librime_index));
  else
    rime_api->select_candidate_on_current_page(session_id, static_cast<size_t>(librime_index));
  _P2cClear(ipc_id);
  return true;
}
