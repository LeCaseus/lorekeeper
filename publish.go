package main

import (
	"bufio"
	"encoding/json"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

const (
	postsDir       = "/home/lecaseus/Notes/website/posts"
	indexJSONPath  = "/home/lecaseus/Notes/website/posts/index.json"
	wordsPerMinute = 250
)

type Post struct {
	Slug     string   `json:"slug"`
	Title    string   `json:"title"`
	Date     string   `json:"date"`
	Summary  string   `json:"summary"`
	Tags     []string `json:"tags"`
	ReadTime string   `json:"readTime"`
	Pinned   bool     `json:"pinned,omitempty"`
}

var (
	nonAlnumSpace = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace    = regexp.MustCompile(`\s+`)
	extraDashes   = regexp.MustCompile(`-+`)
)

func main() {
	if len(os.Args) != 3 || os.Args[1] != "publish" {
		fmt.Fprintln(os.Stderr, "usage: publish publish <path-to-md-file-in-posts-dir>")
		os.Exit(1)
	}

	if err := run(os.Args[2]); err != nil {
		fmt.Fprintln(os.Stderr, "error:", err)
		os.Exit(1)
	}
}

func run(inputPath string) error {
	absPath, err := filepath.Abs(inputPath)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}

	if filepath.Dir(absPath) != postsDir {
		return fmt.Errorf("%s is not directly inside %s", absPath, postsDir)
	}

	if filepath.Ext(absPath) != ".md" {
		return fmt.Errorf("%s is not a .md file", absPath)
	}

	if _, err := os.Stat(absPath); err != nil {
		return fmt.Errorf("file not found: %w", err)
	}

	title := strings.TrimSuffix(filepath.Base(absPath), ".md")
	slug := slugify(title)

	posts, err := loadIndex()
	if err != nil {
		return fmt.Errorf("loading %s: %w", indexJSONPath, err)
	}

	for _, p := range posts {
		if p.Slug == slug {
			return fmt.Errorf("slug %q already exists (title: %q) — rename the file or check index.json", slug, p.Title)
		}
	}

	summary := prompt("summary: ")
	tags := splitTags(prompt("tags (comma-separated): "))

	body, err := os.ReadFile(absPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absPath, err)
	}
	readTime := calcReadTime(string(body))

	newPost := Post{
		Slug:     slug,
		Title:    title,
		Date:     time.Now().Format("2006-01-02T15:04-07:00"),
		Summary:  summary,
		Tags:     tags,
		ReadTime: readTime,
	}

	posts = append(posts, newPost)

	if err := writeIndex(posts); err != nil {
		return fmt.Errorf("writing index.json: %w", err)
	}

	newPath := filepath.Join(postsDir, slug+".md")
	if err := os.Rename(absPath, newPath); err != nil {
		return fmt.Errorf("index.json was written, but renaming the file failed: %w", err)
	}

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n  readTime: %s\n",
		title, slug, newPath, newPost.Date, newPost.ReadTime)
	return nil
}

func slugify(title string) string {
	lower := strings.ToLower(title)
	stripped := nonAlnumSpace.ReplaceAllString(lower, "")
	dashed := whitespace.ReplaceAllString(stripped, "-")
	collapsed := extraDashes.ReplaceAllString(dashed, "-")
	return strings.Trim(collapsed, "-")
}

func calcReadTime(body string) string {
	words := len(strings.Fields(body))
	minutes := int(math.Ceil(float64(words) / wordsPerMinute))
	if minutes < 1 {
		minutes = 1
	}
	if minutes == 1 {
		return "1 min"
	}
	return fmt.Sprintf("%d mins", minutes)
}

func prompt(label string) string {
	fmt.Print(label)
	scanner := bufio.NewScanner(os.Stdin)
	scanner.Scan()
	return strings.TrimSpace(scanner.Text())
}

func splitTags(raw string) []string {
	if raw == "" {
		return []string{}
	}
	parts := strings.Split(raw, ",")
	tags := make([]string, 0, len(parts))
	for _, p := range parts {
		trimmed := strings.TrimSpace(p)
		if trimmed != "" {
			tags = append(tags, trimmed)
		}
	}
	return tags
}

func loadIndex() ([]Post, error) {
	data, err := os.ReadFile(indexJSONPath)
	if err != nil {
		return nil, err
	}
	var posts []Post
	if err := json.Unmarshal(data, &posts); err != nil {
		return nil, fmt.Errorf("parse failed, index.json may be malformed — fix it by hand before retrying: %w", err)
	}
	return posts, nil
}

func writeIndex(posts []Post) error {
	data, err := json.MarshalIndent(posts, "", "  ")
	if err != nil {
		return err
	}

	tmpPath := indexJSONPath + ".tmp"
	if err := os.WriteFile(tmpPath, data, 0644); err != nil {
		return err
	}

	return os.Rename(tmpPath, indexJSONPath)
}
