#include "stdafx.h"
#include "http_task.h"

#include <thread>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace lbz
{
	
	// Serializes outgoing requests: listens are sent in exactly the order they are queued.
	// The instance is intentionally never destroyed (avoids issues when foobar2000 shuts down).
	class send_queue
	{
	public:
		static send_queue& instance()
		{
			static send_queue* q = new send_queue();
			return *q;
		}

		void push(listen_type type, json j)
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_items.emplace_back(type, std::move(j));
			}
			m_cv.notify_one();
		}

	private:
		send_queue()
		{
			std::thread([this]() { run(); }).detach();
		}

		void run()
		{
			for (;;)
			{
				std::pair<listen_type, json> item;
				{
					std::unique_lock<std::mutex> lock(m_mutex);
					m_cv.wait(lock, [this]() { return !m_items.empty(); });
					item = std::move(m_items.front());
					m_items.pop_front();
				}
				http_task task(item.first, item.second);
				task.run();
			}
		}

		std::mutex m_mutex;
		std::condition_variable m_cv;
		std::deque<std::pair<listen_type, json>> m_items;
	};
	
	struct mbid
	{
		std::string primary, secondary, name;
	};

	static const std::vector<mbid> mbids =
	{
		{ "MUSICBRAINZ_ARTISTID", "MUSICBRAINZ ARTIST ID", "artist_mbids" },
		{ "MUSICBRAINZ_ALBUMID", "MUSICBRAINZ ALBUM ID", "release_mbid" },
		{ "MUSICBRAINZ_RELEASEGROUPID", "MUSICBRAINZ RELEASE GROUP ID", "release_group_mbid" },
		{ "MUSICBRAINZ_RELEASETRACKID", "MUSICBRAINZ RELEASE TRACK ID", "track_mbid" },
		{ "MUSICBRAINZ_TRACKID", "MUSICBRAINZ TRACK ID", "recording_mbid" },
		{ "MUSICBRAINZ_WORKID", "MUSICBRAINZ WORK ID", "work_mbids"},
	};

	static const std::vector<std::string> standard_tags =
	{
		"album artist",
		"date",
		"discnumber",
		"isrc",
		"totaldiscs",
		"totaltracks",
		"tracknumber",
	};

	class lbz_play_callback_static : public play_callback_static
	{
	public:
		uint32_t get_flags() override
		{
			return flag_on_playback_new_track |
				flag_on_playback_time |
				flag_on_playback_dynamic_info_track |
				flag_on_playback_stop;
		}

		void on_playback_new_track(metadb_handle_ptr handle) override
		{
			finish_dynamic_track();
			m_counter = 0;
			const double length = handle->get_length();
			if (length >= 5.0 && prefs::check_enabled.get_value())
			{
				const size_t half = static_cast<size_t>(std::round(length / 2));
				m_target = std::min<size_t>(half, 240U);
				m_listened_at = pfc::fileTimeWtoU(pfc::fileTimeNow());
			}
			else
			{
				m_target = SIZE_MAX;
				m_listened_at = 0;
			}
			spam(PFC_string_formatter() << "Track started. Target: " << m_target);
		}

		void on_playback_time(double time) override
		{
			m_counter++;

			const bool dynamic_active = !m_dynamic_artist.empty() && !m_dynamic_title.empty();

			// For dynamic tracks, playing_now is sent by on_playback_dynamic_info_track
			if (m_counter == 2 && !dynamic_active)
			{
				spam("PLAYING_NOW: playback callback triggered");
				submit(listen_type::playing_now);
			}

			// Original handling for regular tracks
			if (m_target != SIZE_MAX)
			{
				if (m_counter == m_target)
				{
					submit(listen_type::single);
				}
			}

			if (dynamic_active)
			{
				if (m_dynamic_last_time > 0 && time >= m_dynamic_last_time)
				{
					const double delta = time - m_dynamic_last_time;

					// Ignore large position jumps, e.g. when seeking
					if (delta <= 5.0)
					{
						m_dynamic_listened_seconds += delta;
					}
				}

				m_dynamic_last_time = time;
				save_dynamic_track();
			}
		}

		void on_playback_dynamic_info(const file_info&) override {}
		
		void on_playback_dynamic_info_track(const file_info& info) override
		{
			const char* artist = info.meta_get("artist", 0);
			const char* title = info.meta_get("title", 0);

			if (artist == nullptr || title == nullptr) return;

			std::string next_artist = artist;
			std::string next_title = title;

			if (m_dynamic_artist.empty())
				load_dynamic_track();

			if (next_artist == m_dynamic_artist &&
				next_title == m_dynamic_title) return;

			// Submit the previous track's single first, then playing_now for the new track.
			// The queue guarantees they are sent in this order
			finish_dynamic_track();

			m_dynamic_artist = next_artist;
			m_dynamic_title = next_title;
			m_dynamic_listened_seconds = 0;
			m_dynamic_last_time = 0;
			m_dynamic_submitted = false;
			m_dynamic_listened_at = pfc::fileTimeWtoU(pfc::fileTimeNow());
			submit(listen_type::playing_now, &m_dynamic_artist, &m_dynamic_title);
			save_dynamic_track();
		}

		void on_playback_edited(metadb_handle_ptr) override {}

		void on_playback_pause(bool state) override
		{
			m_dynamic_last_time = 0;
		}

		void on_playback_seek(double) override
		{
			m_dynamic_last_time = 0;
		}

		void on_playback_starting(play_control::t_track_command, bool) override {}

		void on_playback_stop(play_control::t_stop_reason reason) override
		{
			finish_dynamic_track();
		}

		void on_volume_change(float) override {}

	private:
		bool check_preferences(const metadb_handle_ptr& handle, listen_type type)
		{
			const bool report = type == listen_type::single;

			if (!prefs::check_enabled.get_value()) return false;

			if (!is_valid_token())
			{
				if (report) spam("Token not set. Not submitting.");
				return false;
			}

			if (prefs::check_library.get_value() && !library_manager::get()->is_item_in_library(handle))
			{
				if (report) spam("Track not in Media Library. Not submitting.");
				return false;
			}

			if (prefs::check_skip.get_value() && !prefs::str_query.is_empty())
			{
				search_filter_v2::ptr filter;

				try
				{
					filter = search_filter_manager_v2::get()->create_ex(prefs::str_query.get_ptr(), fb2k::service_new<completion_notify_dummy>(), search_filter_manager_v2::KFlagSuppressNotify);
				}
				catch (...) {}

				if (filter.is_valid())
				{
					metadb_handle_list items = pfc::list_single_ref_t<metadb_handle_ptr>(handle);

					pfc::array_t<bool> mask;
					mask.set_size(items.get_count());
					filter->test_multi(items, mask.get_ptr());
					items.filter_mask(mask.get_ptr());

					if (items.get_count() == 1)
					{
						if (report) spam("Track matches skip query. Not submitting.");
						return false;
					}
				}
			}

			return true;
		}

		bool check_dynamic_preferences()
		{
			if (!prefs::check_enabled.get_value()) return false;

			if (!is_valid_token())
			{
				spam("Token not set. Not submitting.");
				return false;
			}

			return true;
		}

		json get_additional_info(const file_info& info)
		{
			json additional_info = json::object();

			for (const std::string& name : standard_tags)
			{
				std::string value = get_tag(info, name);
				if (!value.empty())
				{
					if (name == "album artist")
					{
						additional_info["albumartist"] = value;
					}
					else if (name == "discnumber" || name == "totaldiscs" || name == "totaltracks" || name == "tracknumber")
					{
						try {
							additional_info[name] = stoi(value);
						}
						catch (const std::invalid_argument&) {
							additional_info[name] = value;
						}
					}
					else
					{
						additional_info[name] = value;
					}
				}
			}

			for (const auto& [primary, secondary, name] : mbids)
			{
				if (name == "artist_mbids" || name == "work_mbids")
				{
					size_t idx = info.meta_find(primary.c_str());
					if (idx == SIZE_MAX) idx = info.meta_find(secondary.c_str());
					if (idx != SIZE_MAX)
					{
						const size_t count = info.meta_enum_value_count(idx);
						std::vector<std::string> values;
						for (size_t i = 0; i < count; ++i)
						{
							const char* value = info.meta_enum_value(idx, i);
							if (is_uuid(value))
							{
								values.emplace_back(value);
							}
						}
						if (values.size() > 0)
						{
							additional_info[name] = values;
						}
					}
				}
				else
				{
					const char* value = info.meta_get(primary.c_str(), 0);
					if (!is_uuid(value)) value = info.meta_get(secondary.c_str(), 0);
					if (is_uuid(value))
					{
						additional_info[name] = value;
					}
				}
			}

			const double length = info.get_length();
			if (length > 0.0)
			{
				additional_info["duration_ms"] = (unsigned long)round(length * 1000);
			}

			if (prefs::check_client_details.get_value()) {
				additional_info["media_player"] = "foobar2000";
				additional_info["media_player_version"] = core_version_info_v2::get()->get_version_as_text();
				additional_info["submission_client"] = "foo_listenbrainz2";
				additional_info["submission_client_version"] = component_version;
			}

			return additional_info;
		}

		std::string get_tag(const file_info& info, const std::string& name)
		{
			if (name == "artist" && !prefs::check_artist_first.get_value())
			{
				if (m_obj.is_empty())
				{
					titleformat_compiler::get()->compile_force(m_obj, "[%artist%]");
				}
				pfc::string8 artist;
				playback_control::get()->playback_format_title(nullptr, artist, m_obj, nullptr, playback_control::display_level_all);
				return artist.get_ptr();
			}
			else
			{
				const char* value = info.meta_get(name.c_str(), 0);
				if (value == nullptr) return std::string();
				return value;
			}
		}

		void submit(
			listen_type type,
			const std::string* artist_override = nullptr,
			const std::string* title_override = nullptr,
			uint64_t listened_at = 0)
		{
			metadb_handle_ptr handle;
			if (!playback_control::get()->get_now_playing(handle)) return;
			const file_info_impl info = handle->get_info_ref()->info();

			std::string artist = artist_override ? *artist_override : get_tag(info, "artist");
			std::string title = title_override ? *title_override : get_tag(info, "title");
			if (artist.empty() || title.empty()) return;
			
			spam(PFC_string_formatter() << "Submitting type: "
				<< (type == listen_type::playing_now ? "playing_now" : "single")
				<< ", artist: " << artist.c_str()
				<< ", title: " << title.c_str());

			if (!check_preferences(handle, type)) return;

			json j = json::object();
			j["payload"] = json::array();
			json track_metadata = json::object();

			track_metadata["artist_name"] = artist;
			track_metadata["track_name"] = title;

			if (type == listen_type::playing_now)
			{
				j["listen_type"] = "playing_now";
			}
			else if (type == listen_type::single)
			{
				j["listen_type"] = "single";
				// Set listening time to start of playback
				j["payload"][0]["listened_at"] = listened_at ? listened_at : m_listened_at;
			}

			const char* album = info.meta_get("album", 0);
			if (album != nullptr)
			{
				track_metadata["release_name"] = album;
			}
			track_metadata["additional_info"] = get_additional_info(info);
			j["payload"][0]["track_metadata"] = track_metadata;

			send_queue::instance().push(type, j);
		}

		void submit_dynamic(
			const std::string& artist,
			const std::string& title,
			uint64_t listened_at)
		{
			if (artist.empty() || title.empty()) return;
			if (!check_dynamic_preferences()) return;

			json j = json::object();
			j["listen_type"] = "single";
			j["payload"] = json::array();
			j["payload"][0]["listened_at"] = listened_at;

			j["payload"][0]["track_metadata"] = {
				{ "artist_name", artist },
				{ "track_name", title }
			};

			send_queue::instance().push(listen_type::single, j);
		}

		void finish_dynamic_track()
		{
			const bool had_dynamic_track =
				!m_dynamic_artist.empty() && !m_dynamic_title.empty();

			if (!m_dynamic_artist.empty() &&
				!m_dynamic_title.empty() &&
				!m_dynamic_submitted &&
				m_dynamic_listened_seconds >= 30.0)
			{
				submit_dynamic(
					m_dynamic_artist,
					m_dynamic_title,
					m_dynamic_listened_at
				);
			}

			m_dynamic_artist.clear();
			m_dynamic_title.clear();
			m_dynamic_listened_seconds = 0;
			m_dynamic_last_time = 0;
			m_dynamic_listened_at = 0;
			m_dynamic_submitted = false;

			if (had_dynamic_track)
				prefs::dynamic_track_cache.reset();
		}

		void save_dynamic_track()
		{
			if (m_dynamic_artist.empty() || m_dynamic_title.empty())
			{
				prefs::dynamic_track_cache.reset();
				return;
			}

			json state = {
				{ "artist", m_dynamic_artist },
				{ "title", m_dynamic_title },
				{ "listened_seconds", m_dynamic_listened_seconds },
				{ "listened_at", m_dynamic_listened_at }
			};

			prefs::dynamic_track_cache.reset();
			prefs::dynamic_track_cache.add(state);
		}

		void load_dynamic_track()
		{
			json cached = prefs::dynamic_track_cache.get_batch(1);

			if (!cached.is_array() || cached.empty())
				return;

			const auto& state = cached[0];

			if (!state.is_object())
				return;

			m_dynamic_artist = state.value("artist", std::string{});
			m_dynamic_title = state.value("title", std::string{});
			m_dynamic_listened_seconds = state.value("listened_seconds", 0.0);
			m_dynamic_listened_at = state.value("listened_at", uint64_t{ 0 });
			m_dynamic_last_time = 0;
			m_dynamic_submitted = false;
		}

		size_t m_counter = 0;
		size_t m_target = SIZE_MAX;
		uint64_t m_listened_at = 0;
		titleformat_object::ptr m_obj;
		std::string m_dynamic_artist;
		std::string m_dynamic_title;
		uint64_t m_dynamic_listened_at = 0;
		bool m_dynamic_submitted = false;
		double m_dynamic_listened_seconds = 0;
		double m_dynamic_last_time = 0;
	};

	FB2K_SERVICE_FACTORY(lbz_play_callback_static);
}
