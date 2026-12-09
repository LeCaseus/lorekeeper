package main

import (
	"bufio"
	"errors"
	"fmt"
	"html"
	"io"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

const (
	repo_root                  = "/home/lecaseus/selfhosted/www"
	posts_dir                  = repo_root + "/content/posts"
	notes_content_dir          = repo_root + "/content/notes"
	site_base_url              = "https://cheztervargas.com"
	default_editor             = "hx"
	default_level              = "note"
	default_note_emoji         = "📝"
	frontmatter_date_layout    = "2006-01-02T15:04:05-07:00"
	note_id_layout             = "20060102150405"
	note_day_layout            = "20060102"
	note_title_date_layout     = "02 January 2006"
	webmention_user_agent      = "lorementions/1.0"
	webmention_request_timeout = 15 * time.Second
	max_discovery_body_bytes   = 1 << 20
	max_excerpt_runes          = 280
	excerpt_search_bytes       = 4000
)

// each level needs a matching .entry-row .lvl[data-lvl="..."] rule in styles.css
var allowed_levels = []string{"info", "warn", "note"}

// each kind needs a matching entry under params.note_kinds in hugo.toml
var kind_emojis = map[string]string{
	"reply":    "↩️",
	"like":     "❤️",
	"quote":    "💬",
}

var err_usage = errors.New("usage")

var (
	non_alphanumeric_or_space = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace_run            = regexp.MustCompile(`\s+`)
	dash_run                  = regexp.MustCompile(`-+`)
	webmention_link_header    = regexp.MustCompile(`<([^>]+)>;\s*rel="?webmention"?`)
	html_link_or_anchor       = regexp.MustCompile(`(?i)<(?:link|a)\s[^>]*>`)
	rel_attribute             = regexp.MustCompile(`(?i)\srel=["']([^"']*)["']`)
	href_attribute            = regexp.MustCompile(`(?i)\shref=["']([^"']*)["']`)
	title_element             = regexp.MustCompile(`(?is)<title[^>]*>(.*?)</title>`)
	e_content_open            = regexp.MustCompile(`(?i)<([a-z][a-z0-9]*)\s[^>]*class=["'][^"']*\be-content\b[^"']*["'][^>]*>`)
	html_tag                  = regexp.MustCompile(`(?s)<[^>]*>`)
	link_text_escaper         = strings.NewReplacer(`\`, `\\`, `[`, `\[`, `]`, `\]`)
)

var (
	standard_input = bufio.NewScanner(os.Stdin)
	http_client    = &http.Client{Timeout: webmention_request_timeout}
)

func main() {
	err := run_command(os.Args[1:])
	if err == nil {
		return
	}
	if errors.Is(err, err_usage) {
		print_usage()
		os.Exit(1)
	}
	fmt.Fprintln(os.Stderr, "error:", err)
	os.Exit(1)
}

func run_command(args []string) error {
	if len(args) == 0 {
		return err_usage
	}

	switch args[0] {
	case "blog":
		if len(args) != 2 {
			return err_usage
		}
		return run_post(args[1])
	case "note":
		return run_note()
	case "like":
		if len(args) != 2 {
			return err_usage
		}
		return run_like(args[1])
	case "repost":
		if len(args) != 2 {
			return err_usage
		}
		return run_repost(args[1])
	case "mention":
		if len(args) < 3 {
			return err_usage
		}
		return run_mention(args[1], args[2:])
	default:
		return err_usage
	}
}

func print_usage() {
	fmt.Fprintln(os.Stderr, "usage:")
	fmt.Fprintln(os.Stderr, "  publish blog <path-to-md-file-in-posts-dir>")
	fmt.Fprintln(os.Stderr, "  publish note")
	fmt.Fprintln(os.Stderr, "  publish like <url>")
	fmt.Fprintln(os.Stderr, "  publish repost <url>")
	fmt.Fprintln(os.Stderr, "  publish mention <source-url-on-this-site> <target-url>...")
}

func run_note() error {
	body, err := compose_in_editor("cv-note-*.md", "")
	if err != nil {
		return err
	}
	body = strings.TrimSpace(body)
	if body == "" {
		return errors.New("note body can't be empty")
	}

	level := pick_level()
	tags := split_tags(prompt("tags (comma-separated, optional): "))
	source_url := prompt("source url (optional -- sends a webmention): ")
	entry_kind := ""
	if source_url != "" {
		entry_kind = "reply"
	}
	return publish_note(body, level, tags, source_url, entry_kind)
}

func publish_note(body, level string, tags []string, source_url, entry_kind string) error {
	published := time.Now()
	id, err := new_note_id(published)
	if err != nil {
		return err
	}
	title, err := build_note_title(published, entry_kind)
	if err != nil {
		return err
	}

	frontmatter := build_note_frontmatter(id, published, title, level, source_url, entry_kind, tags)
	note_path := filepath.Join(notes_content_dir, fmt.Sprintf("%d.md", id))
	if err := write_atomic(note_path, frontmatter+body+"\n"); err != nil {
		return fmt.Errorf("writing %s: %w", note_path, err)
	}

	if err := run_hugo_build(); err != nil {
		return err
	}

	send_webmention_or_warn(fmt.Sprintf("%s/notes/%d/", site_base_url, id), source_url)

	fmt.Printf("note published\n  id: %d\n  title: %s\n  lvl: %s\n  permalink: /notes/%d/\n", id, title, level, id)
	if source_url != "" {
		fmt.Printf("  source: %s (%s)\n", source_url, entry_kind)
	}
	return nil
}

func run_like(target_url string) error {
	if err := check_http_url(target_url); err != nil {
		return err
	}
	page_html, err := fetch_page(target_url)
	if err != nil {
		return err
	}

	body := fmt.Sprintf("Chezter liked %s.", markdown_link(page_title(page_html, target_url), target_url))
	return publish_note(body, default_level, []string{}, target_url, "like")
}

func run_repost(target_url string) error {
	if err := check_http_url(target_url); err != nil {
		return err
	}
	page_html, err := fetch_page(target_url)
	if err != nil {
		return err
	}

	excerpt := extract_excerpt(page_html)
	if excerpt == "" {
		fmt.Fprintln(os.Stderr, "no e-content found on that page, write the quote by hand")
	}
	draft := fmt.Sprintf("Chezter quoted %s—\n\n> %s\n", markdown_link(page_title(page_html, target_url), target_url), excerpt)

	body, err := compose_in_editor("cv-repost-*.md", draft)
	if err != nil {
		return err
	}
	body = strings.TrimSpace(body)
	if body == "" {
		return errors.New("note body can't be empty")
	}
	return publish_note(body, default_level, []string{}, target_url, "quote")
}

func check_http_url(raw_url string) error {
	parsed, err := url.Parse(raw_url)
	if err != nil || parsed.Host == "" || (parsed.Scheme != "http" && parsed.Scheme != "https") {
		return fmt.Errorf("%q is not an http(s) url", raw_url)
	}
	return nil
}

func fetch_page(page_url string) (string, error) {
	request, err := http.NewRequest(http.MethodGet, page_url, nil)
	if err != nil {
		return "", fmt.Errorf("building request: %w", err)
	}
	request.Header.Set("User-Agent", webmention_user_agent)

	response, err := http_client.Do(request)
	if err != nil {
		return "", fmt.Errorf("fetching %s: %w", page_url, err)
	}
	defer response.Body.Close()

	if response.StatusCode >= 400 {
		return "", fmt.Errorf("%s returned %d", page_url, response.StatusCode)
	}
	body, err := io.ReadAll(io.LimitReader(response.Body, max_discovery_body_bytes))
	if err != nil {
		return "", fmt.Errorf("reading %s: %w", page_url, err)
	}
	return string(body), nil
}

func page_title(page_html, page_url string) string {
	if match := title_element.FindStringSubmatch(page_html); match != nil {
		title := strings.TrimSpace(whitespace_run.ReplaceAllString(html.UnescapeString(match[1]), " "))
		if title != "" {
			return title
		}
	}
	if parsed, err := url.Parse(page_url); err == nil {
		return parsed.Host
	}
	return page_url
}

// stops at the first closing tag of the same name, so a nested element ends the excerpt early
func extract_excerpt(page_html string) string {
	match := e_content_open.FindStringSubmatchIndex(page_html)
	if match == nil {
		return ""
	}

	tag_name := page_html[match[2]:match[3]]
	region := page_html[match[1]:min(match[1]+excerpt_search_bytes, len(page_html))]
	if end := strings.Index(region, "</"+tag_name); end >= 0 {
		region = region[:end]
	}

	text := html.UnescapeString(html_tag.ReplaceAllString(region, " "))
	text = strings.TrimSpace(whitespace_run.ReplaceAllString(text, " "))
	return truncate_at_word(text, max_excerpt_runes)
}

func truncate_at_word(text string, max_runes int) string {
	runes := []rune(text)
	if len(runes) <= max_runes {
		return text
	}

	kept := string(runes[:max_runes])
	if cut := strings.LastIndex(kept, " "); cut > 0 {
		kept = kept[:cut]
	}
	return kept + "…"
}

func markdown_link(text, link_url string) string {
	return fmt.Sprintf("[%s](<%s>)", link_text_escaper.Replace(text), link_url)
}

func run_post(draft_path string) error {
	absolute_draft_path, err := filepath.Abs(draft_path)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}
	if filepath.Dir(absolute_draft_path) != posts_dir {
		return fmt.Errorf("%s is not directly inside %s", absolute_draft_path, posts_dir)
	}
	if filepath.Ext(absolute_draft_path) != ".md" {
		return fmt.Errorf("%s is not a .md file", absolute_draft_path)
	}

	body, err := os.ReadFile(absolute_draft_path)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absolute_draft_path, err)
	}

	title := strings.TrimSuffix(filepath.Base(absolute_draft_path), ".md")
	slug := slugify(title)
	if slug == "" {
		return fmt.Errorf("title %q produces an empty slug", title)
	}

	published_path := filepath.Join(posts_dir, slug+".md")
	if published_path != absolute_draft_path && file_exists(published_path) {
		return fmt.Errorf("slug %q already exists at %s; rename the file or resolve the collision", slug, published_path)
	}

	summary := prompt("summary: ")
	categories := split_tags(prompt("categories (comma-separated): "))
	tags := split_tags(prompt("tags (comma-separated): "))

	date := time.Now().Format(frontmatter_date_layout)
	frontmatter := build_frontmatter(title, slug, date, summary, categories, tags)
	if err := write_atomic(published_path, frontmatter+string(body)); err != nil {
		return fmt.Errorf("writing %s: %w", published_path, err)
	}

	if err := remove_original_draft(absolute_draft_path, published_path); err != nil {
		return err
	}

	if err := run_hugo_build(); err != nil {
		return err
	}

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n", title, slug, published_path, date)
	return nil
}

func remove_original_draft(draft_path, published_path string) error {
	if draft_path == published_path {
		return nil
	}
	if err := os.Remove(draft_path); err != nil {
		return fmt.Errorf("wrote %s, but removing the old file %s failed: %w", published_path, draft_path, err)
	}
	return nil
}

func build_note_frontmatter(id int, published time.Time, title, level, source_url, entry_kind string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("+++\n")
	fmt.Fprintf(&frontmatter, "id = %d\n", id)
	fmt.Fprintf(&frontmatter, "slug = %d\n", id)
	fmt.Fprintf(&frontmatter, "title = %s\n", strconv.Quote(title))
	fmt.Fprintf(&frontmatter, "date = %s\n", published.Format(frontmatter_date_layout))
	fmt.Fprintf(&frontmatter, "lvl = %s\n", strconv.Quote(level))
	frontmatter.WriteString("classification = \"NOTE\"\n")
	if source_url != "" {
		fmt.Fprintf(&frontmatter, "source_url = %s\n", strconv.Quote(source_url))
		fmt.Fprintf(&frontmatter, "entry_kind = %s\n", strconv.Quote(entry_kind))
	}
	write_string_list(&frontmatter, "tags", tags)
	frontmatter.WriteString("+++\n\n")
	return frontmatter.String()
}

func build_frontmatter(title, slug, date, summary string, categories, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("+++\n")
	fmt.Fprintf(&frontmatter, "title = %s\n", strconv.Quote(title))
	fmt.Fprintf(&frontmatter, "date = %s\n", date)
	fmt.Fprintf(&frontmatter, "slug = %s\n", strconv.Quote(slug))
	fmt.Fprintf(&frontmatter, "summary = %s\n", strconv.Quote(summary))
	write_string_list(&frontmatter, "categories", categories)
	write_string_list(&frontmatter, "tags", tags)
	frontmatter.WriteString("+++\n\n")
	return frontmatter.String()
}

func write_string_list(frontmatter *strings.Builder, key string, values []string) {
	quoted_values := make([]string, len(values))
	for index, value := range values {
		quoted_values[index] = strconv.Quote(value)
	}
	fmt.Fprintf(frontmatter, "%s = [%s]\n", key, strings.Join(quoted_values, ", "))
}

func compose_in_editor(scratch_pattern, initial_content string) (string, error) {
	scratch_file, err := os.CreateTemp("/tmp", scratch_pattern)
	if err != nil {
		return "", fmt.Errorf("creating scratch file: %w", err)
	}
	scratch_path := scratch_file.Name()
	defer os.Remove(scratch_path)
	scratch_file.Close()
	if err := os.WriteFile(scratch_path, []byte(initial_content), 0600); err != nil {
		return "", fmt.Errorf("writing scratch file: %w", err)
	}

	editor := os.Getenv("EDITOR")
	if editor == "" {
		editor = default_editor
	}

	command := exec.Command(editor, scratch_path)
	command.Stdin = os.Stdin
	command.Stdout = os.Stdout
	command.Stderr = os.Stderr
	if err := command.Run(); err != nil {
		return "", fmt.Errorf("running editor: %w", err)
	}

	content, err := os.ReadFile(scratch_path)
	if err != nil {
		return "", fmt.Errorf("reading scratch file: %w", err)
	}
	return string(content), nil
}

func pick_level() string {
	fmt.Println("lvl:")
	for index, level := range allowed_levels {
		fmt.Printf("  %d) %s\n", index+1, level)
	}

	choice := prompt("choice [default: note]: ")
	if choice == "" {
		return default_level
	}
	if number, err := strconv.Atoi(choice); err == nil && number >= 1 && number <= len(allowed_levels) {
		return allowed_levels[number-1]
	}
	if slices.Contains(allowed_levels, choice) {
		return choice
	}

	fmt.Println("not recognized, defaulting to note")
	return default_level
}

func new_note_id(published time.Time) (int, error) {
	id, err := strconv.Atoi(published.Format(note_id_layout))
	if err != nil {
		return 0, fmt.Errorf("building note id: %w", err)
	}
	for file_exists(filepath.Join(notes_content_dir, fmt.Sprintf("%d.md", id))) {
		id++
	}
	return id, nil
}

func count_notes_on_day(published time.Time) (int, error) {
	entries, err := os.ReadDir(notes_content_dir)
	if os.IsNotExist(err) {
		return 0, nil
	}
	if err != nil {
		return 0, fmt.Errorf("reading %s: %w", notes_content_dir, err)
	}

	day_prefix := published.Format(note_day_layout)
	notes_on_day := 0
	for _, entry := range entries {
		if strings.HasPrefix(entry.Name(), day_prefix) && strings.HasSuffix(entry.Name(), ".md") {
			notes_on_day++
		}
	}
	return notes_on_day, nil
}

func build_note_title(published time.Time, entry_kind string) (string, error) {
	notes_on_day, err := count_notes_on_day(published)
	if err != nil {
		return "", err
	}

	emoji := default_note_emoji
	if kind_emoji, found := kind_emojis[entry_kind]; found {
		emoji = kind_emoji
	}
	return fmt.Sprintf("%s %s // Entry %02d", emoji, published.Format(note_title_date_layout), notes_on_day+1), nil
}

func slugify(title string) string {
	lowercased := strings.ToLower(title)
	alphanumeric_only := non_alphanumeric_or_space.ReplaceAllString(lowercased, "")
	dashed := whitespace_run.ReplaceAllString(alphanumeric_only, "-")
	return strings.Trim(dash_run.ReplaceAllString(dashed, "-"), "-")
}

func run_hugo_build() error {
	command := exec.Command("hugo", "build")
	command.Dir = repo_root
	output, err := command.CombinedOutput()
	fmt.Print(string(output))
	if err != nil {
		return fmt.Errorf("hugo build failed: %w", err)
	}
	return nil
}

func run_mention(source_url string, target_urls []string) error {
	if source_url != site_base_url && !strings.HasPrefix(source_url, site_base_url+"/") {
		return fmt.Errorf("source %s is not on %s", source_url, site_base_url)
	}

	failed := 0
	for _, target_url := range target_urls {
		if err := send_webmention(source_url, target_url); err != nil {
			fmt.Fprintf(os.Stderr, "  %s: %v\n", target_url, err)
			failed++
		}
	}
	if failed > 0 {
		return fmt.Errorf("%d of %d webmentions failed", failed, len(target_urls))
	}
	return nil
}

func send_webmention_or_warn(source_url, target_url string) {
	if target_url == "" {
		return
	}
	if err := send_webmention(source_url, target_url); err != nil {
		fmt.Fprintln(os.Stderr, "webmention warning:", err)
	}
}

func send_webmention(source_url, target_url string) error {
	endpoint, err := discover_webmention_endpoint(target_url)
	if err != nil {
		return err
	}

	response, err := http_client.PostForm(endpoint, url.Values{"source": {source_url}, "target": {target_url}})
	if err != nil {
		return fmt.Errorf("posting to %s: %w", endpoint, err)
	}
	defer response.Body.Close()

	if response.StatusCode >= 400 {
		return fmt.Errorf("webmention endpoint %s returned %d", endpoint, response.StatusCode)
	}
	fmt.Printf("  webmention sent to %s (%d)\n", endpoint, response.StatusCode)
	return nil
}

func discover_webmention_endpoint(target_url string) (string, error) {
	request, err := http.NewRequest(http.MethodGet, target_url, nil)
	if err != nil {
		return "", fmt.Errorf("building request: %w", err)
	}
	request.Header.Set("User-Agent", webmention_user_agent)

	response, err := http_client.Do(request)
	if err != nil {
		return "", fmt.Errorf("fetching target: %w", err)
	}
	defer response.Body.Close()

	link_headers := strings.Join(response.Header.Values("Link"), ", ")
	if match := webmention_link_header.FindStringSubmatch(link_headers); match != nil {
		return resolve_url(target_url, match[1])
	}

	body, err := io.ReadAll(io.LimitReader(response.Body, max_discovery_body_bytes))
	if err != nil {
		return "", fmt.Errorf("reading target body: %w", err)
	}

	endpoint, found := find_endpoint_in_html(string(body))
	if !found {
		return "", fmt.Errorf("no webmention endpoint advertised by %s", target_url)
	}

	return resolve_url(target_url, endpoint)
}

func find_endpoint_in_html(body string) (string, bool) {
	for _, tag := range html_link_or_anchor.FindAllString(body, -1) {
		rel := rel_attribute.FindStringSubmatch(tag)
		if rel == nil || !slices.Contains(strings.Fields(strings.ToLower(rel[1])), "webmention") {
			continue
		}
		if href := href_attribute.FindStringSubmatch(tag); href != nil {
			return href[1], true
		}
	}
	return "", false
}

func resolve_url(base_url, reference string) (string, error) {
	base, err := url.Parse(base_url)
	if err != nil {
		return "", err
	}
	resolved, err := base.Parse(reference)
	if err != nil {
		return "", err
	}
	return resolved.String(), nil
}

func prompt(label string) string {
	fmt.Print(label)
	standard_input.Scan()
	return strings.TrimSpace(standard_input.Text())
}

func split_tags(raw_tags string) []string {
	tags := []string{}
	for _, part := range strings.Split(raw_tags, ",") {
		tag := strings.TrimSpace(part)
		if tag == "" {
			continue
		}
		tags = append(tags, tag)
	}
	return tags
}

func file_exists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

func write_atomic(path, content string) error {
	temporary_path := path + ".tmp"
	if err := os.WriteFile(temporary_path, []byte(content), 0644); err != nil {
		return err
	}
	return os.Rename(temporary_path, path)
}
