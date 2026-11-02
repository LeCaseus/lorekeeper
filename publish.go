// package main

import (
	"bufio"
	"errors"
	"fmt"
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
	repoRoot                 = "/home/lecaseus/selfhosted/www"
	postsDir                 = repoRoot + "/content/posts"
	notesContentDir          = repoRoot + "/content/notes"
	siteBaseURL              = "https://cheztervargas.com"
	defaultEditor            = "hx"
	defaultLevel             = "note"
	frontmatterDateLayout    = "2006-01-02T15:04:05-07:00"
	webmentionRequestTimeout = 15 * time.Second
	maxDiscoveryBodyBytes    = 1 << 20
)

// each level needs a matching .entry-row .lvl[data-lvl="..."] rule in styles.css
var allowedLevels = []string{"info", "warn", "note"}

var errUsage = errors.New("usage")

var (
	nonAlphanumericOrSpace = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespaceRun          = regexp.MustCompile(`\s+`)
	dashRun                = regexp.MustCompile(`-+`)
	webmentionLinkHeader   = regexp.MustCompile(`<([^>]+)>;\s*rel="?webmention"?`)
	webmentionLinkTag      = regexp.MustCompile(`<link[^>]+rel=["']webmention["'][^>]+href=["']([^"']+)["']|<link[^>]+href=["']([^"']+)["'][^>]+rel=["']webmention["']`)
)

var (
	standardInput = bufio.NewScanner(os.Stdin)
	httpClient    = &http.Client{Timeout: webmentionRequestTimeout}
)

func main() {
	err := runCommand(os.Args[1:])
	if err == nil {
		return
	}
	if errors.Is(err, errUsage) {
		printUsage()
		os.Exit(1)
	}
	fmt.Fprintln(os.Stderr, "error:", err)
	os.Exit(1)
}

func runCommand(args []string) error {
	if len(args) == 0 {
		return errUsage
	}

	switch args[0] {
	case "blog":
		if len(args) != 2 {
			return errUsage
		}
		return runPost(args[1])
	case "note":
		return runNote()
	default:
		return errUsage
	}
}

func printUsage() {
	fmt.Fprintln(os.Stderr, "usage:")
	fmt.Fprintln(os.Stderr, "  publish blog <path-to-md-file-in-posts-dir>")
	fmt.Fprintln(os.Stderr, "  publish note")
}

func runNote() error {
	body, err := composeInEditor("cv-note-*.md")
	if err != nil {
		return err
	}
	body = strings.TrimSpace(body)
	if body == "" {
		return errors.New("note body can't be empty")
	}

	level := pickLevel()
	tags := splitTags(prompt("tags (comma-separated, optional): "))
	sourceURL := prompt("source url (optional -- sends a webmention): ")
	mentionType := mentionTypeFor(body, sourceURL)

	id, err := nextNoteID()
	if err != nil {
		return err
	}

	frontmatter := buildNoteFrontmatter(id, time.Now(), level, body, sourceURL, mentionType, tags)
	notePath := filepath.Join(notesContentDir, fmt.Sprintf("%d.md", id))
	if err := writeAtomic(notePath, frontmatter+body+"\n"); err != nil {
		return fmt.Errorf("writing %s: %w", notePath, err)
	}

	if err := runHugoBuild(); err != nil {
		return err
	}

	sendWebmentionOrWarn(fmt.Sprintf("%s/notes/%d/", siteBaseURL, id), sourceURL)

	fmt.Printf("note published\n  id: %d\n  lvl: %s\n  permalink: /notes/%d/\n", id, level, id)
	if sourceURL != "" {
		fmt.Printf("  source: %s (%s)\n", sourceURL, mentionType)
	}
	return nil
}

func runPost(draftPath string) error {
	absoluteDraftPath, err := filepath.Abs(draftPath)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}
	if filepath.Dir(absoluteDraftPath) != postsDir {
		return fmt.Errorf("%s is not directly inside %s", absoluteDraftPath, postsDir)
	}
	if filepath.Ext(absoluteDraftPath) != ".md" {
		return fmt.Errorf("%s is not a .md file", absoluteDraftPath)
	}

	body, err := os.ReadFile(absoluteDraftPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absoluteDraftPath, err)
	}

	title := strings.TrimSuffix(filepath.Base(absoluteDraftPath), ".md")
	slug := slugify(title)
	if slug == "" {
		return fmt.Errorf("title %q produces an empty slug", title)
	}

	publishedPath := filepath.Join(postsDir, slug+".md")
	if publishedPath != absoluteDraftPath && fileExists(publishedPath) {
		return fmt.Errorf("slug %q already exists at %s; rename the file or resolve the collision", slug, publishedPath)
	}

	summary := prompt("summary: ")
	tags := splitTags(prompt("tags (comma-separated): "))
	inReplyTo := prompt("in reply to (url, optional): ")

	date := time.Now().Format(frontmatterDateLayout)
	frontmatter := buildFrontmatter(title, slug, date, summary, inReplyTo, tags)
	if err := writeAtomic(publishedPath, frontmatter+string(body)); err != nil {
		return fmt.Errorf("writing %s: %w", publishedPath, err)
	}

	if err := removeOriginalDraft(absoluteDraftPath, publishedPath); err != nil {
		return err
	}

	if err := runHugoBuild(); err != nil {
		return err
	}

	sendWebmentionOrWarn(fmt.Sprintf("%s/blog/%s/", siteBaseURL, slug), inReplyTo)

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n", title, slug, publishedPath, date)
	return nil
}

func removeOriginalDraft(draftPath, publishedPath string) error {
	if draftPath == publishedPath {
		return nil
	}
	if err := os.Remove(draftPath); err != nil {
		return fmt.Errorf("wrote %s, but removing the old file %s failed: %w", publishedPath, draftPath, err)
	}
	return nil
}

func buildNoteFrontmatter(id int, published time.Time, level, body, sourceURL, mentionType string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("---\n")
	fmt.Fprintf(&frontmatter, "id: %d\n", id)
	fmt.Fprintf(&frontmatter, "slug: %d\n", id)
	fmt.Fprintf(&frontmatter, "title: '%s'\n", yamlSingleQuoteEscape(deriveTitle(body)))
	fmt.Fprintf(&frontmatter, "date: '%s'\n", published.Format(frontmatterDateLayout))
	fmt.Fprintf(&frontmatter, "lvl: %s\n", level)
	frontmatter.WriteString("classification: NOTE\n")
	if sourceURL != "" {
		fmt.Fprintf(&frontmatter, "source_url: '%s'\n", yamlSingleQuoteEscape(sourceURL))
		fmt.Fprintf(&frontmatter, "mention_type: %s\n", mentionType)
	}
	writeTags(&frontmatter, tags)
	frontmatter.WriteString("---\n\n")
	return frontmatter.String()
}

func buildFrontmatter(title, slug, date, summary, inReplyTo string, tags []string) string {
	var frontmatter strings.Builder
	frontmatter.WriteString("---\n")
	fmt.Fprintf(&frontmatter, "title: '%s'\n", yamlSingleQuoteEscape(title))
	fmt.Fprintf(&frontmatter, "date: '%s'\n", date)
	fmt.Fprintf(&frontmatter, "slug: %s\n", slug)
	fmt.Fprintf(&frontmatter, "summary: '%s'\n", yamlSingleQuoteEscape(summary))
	if inReplyTo != "" {
		fmt.Fprintf(&frontmatter, "in_reply_to: '%s'\n", yamlSingleQuoteEscape(inReplyTo))
	}
	writeTags(&frontmatter, tags)
	frontmatter.WriteString("---\n\n")
	return frontmatter.String()
}

// two-space indent matches what prettier produces when content files are edited by hand
func writeTags(frontmatter *strings.Builder, tags []string) {
	frontmatter.WriteString("tags:\n")
	for _, tag := range tags {
		fmt.Fprintf(frontmatter, "  - %s\n", tag)
	}
}

func mentionTypeFor(body, sourceURL string) string {
	if sourceURL == "" {
		return ""
	}
	if hasOwnCommentary(body) {
		return "reply"
	}
	return "repost"
}

func hasOwnCommentary(body string) bool {
	for _, line := range strings.Split(body, "\n") {
		trimmedLine := strings.TrimSpace(line)
		if trimmedLine != "" && !strings.HasPrefix(trimmedLine, ">") {
			return true
		}
	}
	return false
}

func composeInEditor(scratchPattern string) (string, error) {
	scratchFile, err := os.CreateTemp("/tmp", scratchPattern)
	if err != nil {
		return "", fmt.Errorf("creating scratch file: %w", err)
	}
	scratchPath := scratchFile.Name()
	defer os.Remove(scratchPath)
	scratchFile.Close()

	editor := os.Getenv("EDITOR")
	if editor == "" {
		editor = defaultEditor
	}

	command := exec.Command(editor, scratchPath)
	command.Stdin = os.Stdin
	command.Stdout = os.Stdout
	command.Stderr = os.Stderr
	if err := command.Run(); err != nil {
		return "", fmt.Errorf("running editor: %w", err)
	}

	content, err := os.ReadFile(scratchPath)
	if err != nil {
		return "", fmt.Errorf("reading scratch file: %w", err)
	}
	return string(content), nil
}

func pickLevel() string {
	fmt.Println("lvl:")
	for index, level := range allowedLevels {
		fmt.Printf("  %d) %s\n", index+1, level)
	}

	choice := prompt("choice [default: note]: ")
	if choice == "" {
		return defaultLevel
	}
	if number, err := strconv.Atoi(choice); err == nil && number >= 1 && number <= len(allowedLevels) {
		return allowedLevels[number-1]
	}
	if slices.Contains(allowedLevels, choice) {
		return choice
	}

	fmt.Println("not recognized, defaulting to note")
	return defaultLevel
}

func nextNoteID() (int, error) {
	entries, err := os.ReadDir(notesContentDir)
	if os.IsNotExist(err) {
		return 1, nil
	}
	if err != nil {
		return 0, fmt.Errorf("reading %s: %w", notesContentDir, err)
	}

	highestID := 0
	for _, entry := range entries {
		id, err := strconv.Atoi(strings.TrimSuffix(entry.Name(), ".md"))
		if entry.IsDir() || err != nil {
			continue
		}
		highestID = max(highestID, id)
	}
	return highestID + 1, nil
}

func stripBlockquoteMarkers(text string) string {
	lines := strings.Split(text, "\n")
	cleanedLines := make([]string, 0, len(lines))
	for _, line := range lines {
		cleanedLine := strings.TrimSpace(strings.TrimPrefix(strings.TrimSpace(line), ">"))
		cleanedLines = append(cleanedLines, cleanedLine)
	}
	return strings.Join(cleanedLines, " ")
}

func deriveTitle(body string) string {
	const maxRunes = 60

	collapsedText := whitespaceRun.ReplaceAllString(strings.TrimSpace(stripBlockquoteMarkers(body)), " ")
	runes := []rune(collapsedText)
	if len(runes) <= maxRunes {
		return collapsedText
	}

	truncated := string(runes[:maxRunes])
	if lastSpace := strings.LastIndex(truncated, " "); lastSpace > 0 {
		truncated = truncated[:lastSpace]
	}
	return truncated + "…"
}

func slugify(title string) string {
	lowercased := strings.ToLower(title)
	alphanumericOnly := nonAlphanumericOrSpace.ReplaceAllString(lowercased, "")
	dashed := whitespaceRun.ReplaceAllString(alphanumericOnly, "-")
	return strings.Trim(dashRun.ReplaceAllString(dashed, "-"), "-")
}

func runHugoBuild() error {
	command := exec.Command("hugo", "build")
	command.Dir = repoRoot
	output, err := command.CombinedOutput()
	fmt.Print(string(output))
	if err != nil {
		return fmt.Errorf("hugo build failed: %w", err)
	}
	return nil
}

func sendWebmentionOrWarn(sourceURL, targetURL string) {
	if targetURL == "" {
		return
	}
	if err := sendWebmention(sourceURL, targetURL); err != nil {
		fmt.Fprintln(os.Stderr, "webmention warning:", err)
	}
}

func sendWebmention(sourceURL, targetURL string) error {
	endpoint, err := discoverWebmentionEndpoint(targetURL)
	if err != nil {
		return err
	}

	response, err := httpClient.PostForm(endpoint, url.Values{"source": {sourceURL}, "target": {targetURL}})
	if err != nil {
		return fmt.Errorf("posting to %s: %w", endpoint, err)
	}
	defer response.Body.Close()

	if response.StatusCode >= 400 {
		return fmt.Errorf("webmention endpoint %s returned %d", endpoint, response.StatusCode)
	}
	return nil
}

func discoverWebmentionEndpoint(targetURL string) (string, error) {
	response, err := httpClient.Get(targetURL)
	if err != nil {
		return "", fmt.Errorf("fetching target: %w", err)
	}
	defer response.Body.Close()

	linkHeaders := strings.Join(response.Header.Values("Link"), ", ")
	if match := webmentionLinkHeader.FindStringSubmatch(linkHeaders); match != nil {
		return resolveURL(targetURL, match[1])
	}

	body, err := io.ReadAll(io.LimitReader(response.Body, maxDiscoveryBodyBytes))
	if err != nil {
		return "", fmt.Errorf("reading target body: %w", err)
	}

	match := webmentionLinkTag.FindStringSubmatch(string(body))
	if match == nil {
		return "", fmt.Errorf("no webmention endpoint advertised by %s", targetURL)
	}

	endpoint := match[1]
	if endpoint == "" {
		endpoint = match[2]
	}
	return resolveURL(targetURL, endpoint)
}

func resolveURL(baseURL, reference string) (string, error) {
	base, err := url.Parse(baseURL)
	if err != nil {
		return "", err
	}
	resolved, err := base.Parse(reference)
	if err != nil {
		return "", err
	}
	return resolved.String(), nil
}

func yamlSingleQuoteEscape(value string) string {
	return strings.ReplaceAll(value, "'", "''")
}

func prompt(label string) string {
	fmt.Print(label)
	standardInput.Scan()
	return strings.TrimSpace(standardInput.Text())
}

func splitTags(rawTags string) []string {
	tags := []string{}
	for _, part := range strings.Split(rawTags, ",") {
		tag := strings.TrimSpace(part)
		if tag == "" {
			continue
		}
		tags = append(tags, tag)
	}
	return tags
}

func fileExists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

func writeAtomic(path, content string) error {
	temporaryPath := path + ".tmp"
	if err := os.WriteFile(temporaryPath, []byte(content), 0644); err != nil {
		return err
	}
	return os.Rename(temporaryPath, path)
}
